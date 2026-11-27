#!/usr/bin/env python3
"""
Differential fuzzer for the front end and optimizer.

Generates random C functions (integer types from _Bool to unsigned long
long plus double, casts, all arithmetic/bitwise/shift/comparison/logical
operators, ?:, if/else, while, do/while, for, break/continue, switch with
fallthrough and default, nested scopes with shadowing), then for random
arguments compares:
  - GCC: the function compiled and run (the oracle), and
  - xcc: its optimized Sea of Nodes graph, read back from the dot output
    and executed by an interpreter in this file.
A reference evaluator implementing C's conversion rules skips argument
sets that hit undefined behaviour (signed overflow, bad shifts, division
by zero, out-of-range float conversion), where any result is allowed.

usage: tests/fuzz.py [functions=200] [seed]
"""
import math, os, random, re, struct, subprocess, sys, tempfile

sys.setrecursionlimit(100000)

FUNCS_PER_FILE = 40
ARGS_PER_FUNC = 6
MAX_STEPS = 200000

# ---------------------------------------------------------------- types

INT_TYPES = {
    # name: (bits, signed, rank)
    '_Bool': (1, False, 0),
    'char': (8, True, 1), 'signed char': (8, True, 1), 'unsigned char': (8, False, 1),
    'short': (16, True, 2), 'unsigned short': (16, False, 2),
    'int': (32, True, 3), 'unsigned int': (32, False, 3),
    'long': (64, True, 4), 'unsigned long': (64, False, 4),
    'long long': (64, True, 5), 'unsigned long long': (64, False, 5),
}
VAR_TYPES = list(INT_TYPES) + ['double']

class UB(Exception):
    pass

def is_float(t):
    return t == 'double'

def wrap(t, v):
    """Convert an integer value to integer type t (modular, as GCC does)."""
    bits, signed, _ = INT_TYPES[t]
    if t == '_Bool':
        return 1 if v else 0
    v &= (1 << bits) - 1
    if signed and v >> (bits - 1):
        v -= 1 << bits
    return v

def in_range(t, v):
    bits, signed, _ = INT_TYPES[t]
    if signed:
        return -(1 << (bits - 1)) <= v < (1 << (bits - 1))
    return 0 <= v < (1 << bits)

def convert(v, frm, to):
    if to == frm:
        return v
    if to == '_Bool':
        return 1 if v != 0 else 0
    if is_float(to):
        return float(v)
    if is_float(frm):
        if math.isnan(v) or math.isinf(v):
            raise UB()
        t = math.trunc(v)
        if not in_range(to, t):
            raise UB()
        return t
    return wrap(to, v)

def promote(t):
    if is_float(t):
        return t
    return 'int' if INT_TYPES[t][2] < 3 else t

def unsigned_of(t):
    return {'int': 'unsigned int', 'long': 'unsigned long', 'long long': 'unsigned long long'}.get(t, t)

def usual(a, b):
    if is_float(a) or is_float(b):
        return 'double'
    a, b = promote(a), promote(b)
    if a == b:
        return a
    (ba, sa, ra), (bb, sb, rb) = INT_TYPES[a], INT_TYPES[b]
    if sa == sb:
        return a if ra >= rb else b
    u, s = (b, a) if sa else (a, b)
    if INT_TYPES[u][2] >= INT_TYPES[s][2]:
        return u
    if INT_TYPES[s][0] > INT_TYPES[u][0]:
        return s
    return unsigned_of(s)

def cdiv(a, b):
    q = abs(a) // abs(b)
    return q if (a < 0) == (b < 0) else -q

def arith(op, t, x, y):
    """x op y in type t (both already converted); raises UB."""
    if is_float(t):
        if op == '+': return x + y
        if op == '-': return x - y
        if op == '*': return x * y
        if op == '/':
            if y == 0:
                raise UB()
            return x / y
        raise ValueError(op)
    signed = INT_TYPES[t][1]
    if op in '/%' and y == 0:
        raise UB()
    if op == '+': r = x + y
    elif op == '-': r = x - y
    elif op == '*': r = x * y
    elif op == '/': r = cdiv(x, y)
    elif op == '%': r = x - cdiv(x, y) * y
    elif op == '&': r = x & y
    elif op == '|': r = x | y
    elif op == '^': r = x ^ y
    else: raise ValueError(op)
    if signed and not in_range(t, r):
        raise UB()
    return wrap(t, r)

# ---------------------------------------------------------------- generator

class Gen:
    def __init__(self, rng):
        self.rng = rng
        self.scopes = [[('a', 'int'), ('b', 'int')]]
        self.names = 0
        self.loop_depth = 0
        self.switch_depth = 0
        self.protected = set()  # loop counters: never assigned by the body

    def visible(self):
        seen = {}
        for scope in self.scopes:
            for name, t in scope:
                seen[name] = t
        seen.pop(getattr(self, 'hidden', None), None)
        return seen

    def assignable(self):
        return [(n, t) for n, t in self.visible().items() if n not in self.protected]

    def constant(self):
        r = self.rng
        k = r.random()
        if k < 0.6:
            return ('const', r.choice([0, 1, 2, 3, 5, 7, 10, 100, -1, -3]), 'int')
        if k < 0.7:
            return ('const', r.choice([1, 3, 200, 4000000000]), 'unsigned int')
        if k < 0.8:
            return ('const', r.choice([1, 5, 1 << 40, -7]), 'long')
        if k < 0.9:
            return ('const', r.choice([0.5, 2.0, -1.25, 3.0]), 'double')
        return ('const', r.choice([ord('a'), ord('0'), 0]), 'char')

    def expr(self, depth):
        r = self.rng
        k = r.random()
        if depth <= 0 or k < 0.25:
            if r.random() < 0.35:
                return self.constant()
            name, t = r.choice(list(self.visible().items()))
            return ('var', name, t)
        if k < 0.35:
            return ('unary', r.choice('-~!'), self.expr(depth - 1))
        if k < 0.45:
            return ('cast', r.choice(VAR_TYPES), self.expr(depth - 1))
        if k < 0.52:
            return ('cond', self.expr(depth - 1), self.expr(depth - 1), self.expr(depth - 1))
        op = r.choice(['+', '-', '*', '/', '%', '&', '|', '^', '<<', '>>',
                       '<', '>', '<=', '>=', '==', '!=', '&&', '||'])
        return ('bin', op, self.expr(depth - 1), self.expr(depth - 1))

    def new_name(self):
        outer = [n for s in self.scopes[:-1] for n, _ in s
                 if n not in self.protected and all(n != m for m, _ in self.scopes[-1])]
        if outer and self.rng.random() < 0.25:
            return self.rng.choice(outer)
        self.names += 1
        return 'v%d' % self.names

    def block(self, n, depth):
        self.scopes.append([])
        body = self.stmts(n, depth)
        self.scopes.pop()
        return ('block', body)

    def counter(self):
        self.names += 1
        return 'i%d' % self.names

    def stmts(self, n, depth):
        r = self.rng
        out = []
        for _ in range(n):
            k = r.random()
            targets = self.assignable()
            if k < 0.22:
                name, t = self.new_name(), r.choice(VAR_TYPES)
                # A variable is in scope (uninitialized) in its own initializer:
                # keep its name, possibly shadowing an outer one, out of it.
                self.hidden = name
                init = self.expr(3)
                self.hidden = None
                self.scopes[-1].append((name, t))
                out.append(('decl', name, t, init))
            elif k < 0.38 and targets:
                name, t = r.choice(targets)
                out.append(('assign', name, self.expr(3)))
            elif k < 0.46 and targets:
                name, t = r.choice(targets)
                ops = ['+', '-', '*', '/'] + ([] if is_float(t) else ['%', '&', '|', '^', '<<', '>>'])
                out.append(('compound', name, r.choice(ops), self.expr(2)))
            elif k < 0.52 and targets:
                name, t = r.choice(targets)
                out.append(('incdec', name, r.choice(['++', '--']), r.random() < 0.5))
            elif k < 0.62 and depth < 3:
                out.append(('if', self.expr(2), self.block(r.randint(1, 3), depth + 1),
                            self.block(r.randint(0, 2), depth + 1) if r.random() < 0.6 else None))
            elif k < 0.72 and depth < 3 and self.loop_depth < 2:
                kind = r.choice(['while', 'do', 'for'])
                c = self.counter()
                self.loop_depth += 1
                self.protected.add(c)
                self.scopes.append([(c, 'int')])
                body = self.stmts(r.randint(1, 3), depth + 1)
                self.scopes.pop()
                self.protected.discard(c)
                self.loop_depth -= 1
                out.append(('loop', kind, c, r.randint(0, 4), body))
            elif k < 0.78 and depth < 3 and self.switch_depth < 1:
                self.switch_depth += 1
                cases = []
                values = r.sample(range(-2, 6), r.randint(1, 4))
                for v in values:
                    self.scopes.append([])
                    cases.append((v, self.stmts(r.randint(0, 2), depth + 1), r.random() < 0.7))
                    self.scopes.pop()
                default = None
                if r.random() < 0.6:
                    self.scopes.append([])
                    default = (r.randint(0, len(cases)), self.stmts(r.randint(0, 2), depth + 1), r.random() < 0.7)
                    self.scopes.pop()
                self.switch_depth -= 1
                out.append(('switch', self.expr(2), cases, default))
            elif k < 0.84 and self.loop_depth and depth > 0:
                out.append(('jump', r.choice(['break', 'continue']), self.expr(1)))
            elif k < 0.88 and depth < 3:
                out.append(self.block(r.randint(1, 3), depth + 1))
        return out

# ---------------------------------------------------------------- C output

def c_const(v, t):
    if t == 'double':
        return repr(float(v))
    if t == 'char':
        return "'%s'" % chr(v) if v else "'\\0'"
    s = {'unsigned int': 'u', 'long': 'l'}.get(t, '')
    return ('(%d%s)' % (v, s)) if v < 0 else ('%d%s' % (v, s))

def c_expr(e):
    k = e[0]
    if k == 'const': return c_const(e[1], e[2])
    if k == 'var': return e[1]
    if k == 'unary': return '%s(%s)' % (e[1], c_expr(e[2]))
    if k == 'cast': return '(%s)(%s)' % (e[1], c_expr(e[2]))
    if k == 'cond': return '(%s ? %s : %s)' % (c_expr(e[1]), c_expr(e[2]), c_expr(e[3]))
    return '(%s %s %s)' % (c_expr(e[2]), e[1], c_expr(e[3]))

def c_stmts(stmts, ind):
    pad = '\t' * ind
    out = []
    for s in stmts:
        k = s[0]
        if k == 'decl': out.append('%s%s %s = %s;' % (pad, s[2], s[1], c_expr(s[3])))
        elif k == 'assign': out.append('%s%s = %s;' % (pad, s[1], c_expr(s[2])))
        elif k == 'compound': out.append('%s%s %s= %s;' % (pad, s[1], s[2], c_expr(s[3])))
        elif k == 'incdec': out.append(pad + (s[2] + s[1] if s[3] else s[1] + s[2]) + ';')
        elif k == 'block':
            out.append(pad + '{')
            out += c_stmts(s[1], ind + 1)
            out.append(pad + '}')
        elif k == 'if':
            out.append('%sif (%s) {' % (pad, c_expr(s[1])))
            out += c_stmts(s[2][1], ind + 1)
            if s[3] is not None:
                out.append(pad + '} else {')
                out += c_stmts(s[3][1], ind + 1)
            out.append(pad + '}')
        elif k == 'loop':
            _, kind, c, n, body = s
            if kind == 'for':
                out.append('%sfor (int %s = 0; %s < %d; %s++) {' % (pad, c, c, n, c))
                out += c_stmts(body, ind + 1)
                out.append(pad + '}')
            elif kind == 'while':
                out.append('%s{ int %s = 0; while (%s < %d) { %s++;' % (pad, c, c, n, c))
                out += c_stmts(body, ind + 1)
                out.append(pad + '} }')
            else:
                out.append('%s{ int %s = 0; do { %s++;' % (pad, c, c))
                out += c_stmts(body, ind + 1)
                out.append('%s} while (%s < %d); }' % (pad, c, n))
        elif k == 'switch':
            _, sel, cases, default = s
            out.append('%sswitch (%s) {' % (pad, c_expr(sel)))
            for i, (v, body, brk) in enumerate(cases):
                if default and default[0] == i:
                    out.append(pad + 'default: {')
                    out += c_stmts(default[1], ind + 1)
                    out.append(pad + '\t%s}' % ('break; ' if default[2] else ''))
                out.append('%scase %d: {' % (pad, v))
                out += c_stmts(body, ind + 1)
                out.append(pad + '\t%s}' % ('break; ' if brk else ''))
            if default and default[0] == len(cases):
                out.append(pad + 'default: {')
                out += c_stmts(default[1], ind + 1)
                out.append(pad + '\t%s}' % ('break; ' if default[2] else ''))
            out.append(pad + '}')
        elif k == 'jump':
            out.append('%sif (%s) %s;' % (pad, c_expr(s[2]), s[1]))
    return out

# ---------------------------------------------------------------- reference evaluator

class Break(Exception): pass
class Continue(Exception): pass

def lookup(env, name):
    for scope in reversed(env):
        if name in scope:
            return scope[name]
    raise KeyError(name)

def store(env, name, v):
    for scope in reversed(env):
        if name in scope:
            scope[name] = (scope[name][0], v)
            return

def ev(e, env):
    """Returns (type, value)."""
    k = e[0]
    if k == 'const':
        t = e[2]
        return t, (float(e[1]) if t == 'double' else wrap(t, e[1]))
    if k == 'var':
        return lookup(env, e[1])
    if k == 'cast':
        t, v = ev(e[2], env)
        return e[1], convert(v, t, e[1])
    if k == 'unary':
        t, v = ev(e[2], env)
        if e[1] == '!':
            return 'int', int(v == 0)
        if e[1] == '~' and is_float(t):
            raise UB()  # not generated as valid C; skip
        p = promote(t)
        v = convert(v, t, p)
        if e[1] == '-':
            r = -v
            if not is_float(p) and INT_TYPES[p][1] and not in_range(p, r):
                raise UB()
            return p, (r if is_float(p) else wrap(p, r))
        return p, wrap(p, ~v)
    if k == 'cond':
        ct, cv = ev(e[1], env)
        (xt, _), (yt, _) = types_of(e[2], env), types_of(e[3], env)
        rt = usual(xt, yt)
        t, v = ev(e[2] if cv != 0 else e[3], env)
        return rt, convert(v, t, rt)
    op = e[1]
    if op in ('&&', '||'):
        lt, lv = ev(e[2], env)
        if op == '&&' and lv == 0: return 'int', 0
        if op == '||' and lv != 0: return 'int', 1
        rt, rv = ev(e[3], env)
        return 'int', int(rv != 0)
    lt, lv = ev(e[2], env)
    rt, rv = ev(e[3], env)
    if op in ('<<', '>>'):
        if is_float(lt) or is_float(rt):
            raise UB()
        pl, pr = promote(lt), promote(rt)
        x, n = convert(lv, lt, pl), convert(rv, rt, pr)
        bits = INT_TYPES[pl][0]
        if n < 0 or n >= bits:
            raise UB()
        if op == '>>':
            return pl, x >> n
        if INT_TYPES[pl][1]:
            if x < 0 or not in_range(pl, x << n):
                raise UB()
            return pl, x << n
        return pl, wrap(pl, x << n)
    t = usual(lt, rt)
    x, y = convert(lv, lt, t), convert(rv, rt, t)
    if op in ('<', '>', '<=', '>=', '==', '!='):
        return 'int', int({'<': x < y, '>': x > y, '<=': x <= y, '>=': x >= y, '==': x == y, '!=': x != y}[op])
    if is_float(t) and op in '%&|^':
        raise UB()
    return t, arith(op, t, x, y)

def types_of(e, env):
    """The type of an expression without evaluating it (for ?: result types)."""
    k = e[0]
    if k == 'const': return e[2], None
    if k == 'var': return lookup(env, e[1])[0], None
    if k == 'cast': return e[1], None
    if k == 'unary': return ('int' if e[1] == '!' else promote(types_of(e[2], env)[0])), None
    if k == 'cond': return usual(types_of(e[2], env)[0], types_of(e[3], env)[0]), None
    op = e[1]
    if op in ('&&', '||', '<', '>', '<=', '>=', '==', '!='): return 'int', None
    if op in ('<<', '>>'): return promote(types_of(e[2], env)[0]), None
    return usual(types_of(e[2], env)[0], types_of(e[3], env)[0]), None

def check_types(e, env):
    """Reject expressions that are not valid C (float operands of integer operators)."""
    k = e[0]
    if k in ('const', 'var'): return True
    if k == 'cast': return check_types(e[2], env)
    if k == 'unary':
        return check_types(e[2], env) and not (e[1] == '~' and is_float(types_of(e[2], env)[0]))
    if k == 'cond': return all(check_types(x, env) for x in e[1:])
    op = e[1]
    if not (check_types(e[2], env) and check_types(e[3], env)): return False
    if op in ('%', '&', '|', '^', '<<', '>>'):
        return not is_float(types_of(e[2], env)[0]) and not is_float(types_of(e[3], env)[0])
    return True

def run(stmts, env):
    for s in stmts:
        k = s[0]
        if k == 'decl':
            t, v = ev(s[3], env)
            env[-1][s[1]] = (s[2], convert(v, t, s[2]))
        elif k == 'assign':
            vt = lookup(env, s[1])[0]
            t, v = ev(s[2], env)
            store(env, s[1], convert(v, t, vt))
        elif k == 'compound':
            vt, cur = lookup(env, s[1])
            t, v = ev(('bin', s[2], ('var', s[1], vt), s[3]), env)
            store(env, s[1], convert(v, t, vt))
        elif k == 'incdec':
            vt, cur = lookup(env, s[1])
            t, v = ev(('bin', '+' if s[2] == '++' else '-', ('var', s[1], vt), ('const', 1, 'int')), env)
            store(env, s[1], convert(v, t, vt))
        elif k == 'block':
            env.append({})
            try:
                run(s[1], env)
            finally:
                env.pop()
        elif k == 'if':
            t, c = ev(s[1], env)
            if c != 0:
                run([s[2]], env)
            elif s[3] is not None:
                run([s[3]], env)
        elif k == 'loop':
            _, kind, c, n, body = s
            env.append({c: ('int', 0)})
            try:
                while True:
                    if kind == 'for' and not lookup(env, c)[1] < n:
                        break
                    if kind == 'while':
                        if not lookup(env, c)[1] < n:
                            break
                        store(env, c, lookup(env, c)[1] + 1)
                    if kind == 'do':
                        store(env, c, lookup(env, c)[1] + 1)
                    try:
                        env.append({})
                        try:
                            run(body, env)
                        finally:
                            env.pop()
                    except Continue:
                        pass
                    except Break:
                        break
                    if kind == 'for':
                        store(env, c, lookup(env, c)[1] + 1)
                    if kind == 'do' and not lookup(env, c)[1] < n:
                        break
            finally:
                env.pop()
        elif k == 'switch':
            _, sel, cases, default = s
            t, v = ev(sel, env)
            v = convert(v, t, promote(t))
            labels = []
            for i, (cv, body, brk) in enumerate(cases):
                if default and default[0] == i:
                    labels.append((None, default[1], default[2]))
                labels.append((cv, body, brk))
            if default and default[0] == len(cases):
                labels.append((None, default[1], default[2]))
            # Case values are converted to the promoted selector type (C11 6.8.4.2p5).
            pt = promote(t)
            start = next((i for i, l in enumerate(labels) if l[0] is not None and wrap(pt, l[0]) == v), None)
            if start is None:
                start = next((i for i, l in enumerate(labels) if l[0] is None), None)
            if start is not None:
                try:
                    for _, body, brk in labels[start:]:
                        env.append({})
                        try:
                            run(body, env)
                        finally:
                            env.pop()
                        if brk:
                            break
                except Break:
                    pass
        elif k == 'jump':
            t, c = ev(s[2], env)
            if c != 0:
                raise Break() if s[1] == 'break' else Continue()

def reference(func, ret, a, b):
    stmts, result = func
    env = [{'a': ('int', a), 'b': ('int', b)}]
    run(stmts, env)
    t, v = ev(result, env)
    return convert(v, t, ret)

def valid(stmts, env_types):
    """All expressions are valid C for their operand types."""
    scopes = [dict(env_types)]
    def walk(ss):
        for s in ss:
            k = s[0]
            env = [{n: (t, 0) for n, t in sc.items()} for sc in scopes]
            exprs = {'decl': [s[3]] if k == 'decl' else [], 'assign': [s[2]] if k == 'assign' else [],
                     'compound': [s[3]] if k == 'compound' else [], 'if': [s[1]] if k == 'if' else [],
                     'switch': [s[1]] if k == 'switch' else [], 'jump': [s[2]] if k == 'jump' else []}.get(k, [])
            for e in exprs:
                if not check_types(e, env):
                    return False
            if k == 'compound':
                vt = lookup(env, s[1])[0]
                if is_float(vt) and s[2] in ('%', '&', '|', '^', '<<', '>>'):
                    return False
                if s[2] in ('%', '&', '|', '^', '<<', '>>') and is_float(types_of(s[3], env)[0]):
                    return False
            if k == 'switch' and is_float(types_of(s[1], env)[0]):
                return False
            if k == 'decl':
                scopes[-1][s[1]] = s[2]
            if k == 'block':
                scopes.append({})
                ok = walk(s[1])
                scopes.pop()
                if not ok: return False
            if k == 'if':
                for b in (s[2], s[3]):
                    if b is not None:
                        scopes.append({})
                        ok = walk(b[1])
                        scopes.pop()
                        if not ok: return False
            if k == 'loop':
                scopes.append({s[2]: 'int'})
                ok = walk(s[4])
                scopes.pop()
                if not ok: return False
            if k == 'switch':
                bodies = [c[1] for c in s[2]] + ([s[3][1]] if s[3] else [])
                for body in bodies:
                    scopes.append({})
                    ok = walk(body)
                    scopes.pop()
                    if not ok: return False
        return True
    return walk(stmts)

# ---------------------------------------------------------------- graph interpreter

def parse_dot(text):
    funcs, cur = {}, None
    for line in text.splitlines():
        m = re.match(r'label="(\w+)";', line)
        if m:
            cur = funcs.setdefault(m.group(1), ({}, {}))
            continue
        m = re.match(r'(f\d+_\d+) \[.*label="([^"]*)"\]', line)
        if m:
            cur[0][m.group(1)] = m.group(2)
            continue
        m = re.match(r'(f\d+_\d+) -> (f\d+_\d+)', line)
        if m:
            cur[1].setdefault(m.group(1), []).append(m.group(2))
    return funcs

def f32(x):
    return struct.unpack('f', struct.pack('f', x))[0] if math.isfinite(x) else x

def norm(bits, v):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v

def split(label):
    """'+:i32' -> ('+', 'i', 32); 'Start' -> ('Start', None, 0)."""
    if ':' in label:
        name, ty = label.rsplit(':', 1)
        return name, ty[0], int(ty[1:])
    return label, None, 0

class Graph:
    def __init__(self, nodes, inputs):
        self.nodes, self.inputs = nodes, inputs
        self.users = {}
        for n, ins in inputs.items():
            for i in ins:
                self.users.setdefault(i, []).append(n)
        self.start = next(n for n, l in nodes.items() if l == 'Start')

    def label(self, n):
        return split(self.nodes[n])

    def value(self, n, args, phis, memo):
        if n in memo:
            return memo[n]
        name, kind, bits = self.label(n)
        ins = self.inputs.get(n, [])
        if name.startswith('#'):
            v = float(name[1:]) if kind == 'f' else int(name[1:])
        elif name.startswith('Param '):
            v = args[int(name[6:])]
            v = norm(bits, v)
        elif name == 'Phi':
            v = phis[n]
        else:
            xs = [self.value(i, args, phis, memo) for i in ins]
            v = self.op(name, kind, bits, xs, [self.label(i) for i in ins])
        memo[n] = v
        return v

    def op(self, name, kind, bits, xs, in_labels):
        ib = in_labels[0][2] if in_labels else bits
        x = xs[0]
        y = xs[1] if len(xs) > 1 else None
        def u(v, b): return v & ((1 << b) - 1)
        if kind == 'f':
            r = {'+f': lambda: x + y, '-f': lambda: x - y, '*f': lambda: x * y,
                 '/f': lambda: (x / y if y != 0 else math.copysign(math.inf, x) * math.copysign(1, y) if x != 0 and not math.isnan(x) else math.nan),
                 'negf': lambda: -x, 'sitofp': lambda: float(x), 'uitofp': lambda: float(u(x, ib)),
                 'fpext': lambda: x, 'fptrunc': lambda: f32(x)}[name]()
            return f32(r) if bits == 32 else r
        if name in ('==f', '!=f', '<f', '<=f'):
            return int({'==f': x == y, '!=f': x != y, '<f': x < y, '<=f': x <= y}[name])
        if name in ('fptosi', 'fptoui'):
            return norm(bits, math.trunc(x))
        if name in ('==', '!=', '<s', '<=s', '<u', '<=u'):
            if name in ('<u', '<=u'):
                x, y = u(x, ib), u(y, ib)
            return int({'==': x == y, '!=': x != y, '<s': x < y, '<=s': x <= y, '<u': x < y, '<=u': x <= y}[name])
        if name == 'trunc': return norm(bits, x)
        if name == 'sext': return x
        if name == 'zext': return u(x, ib)
        if name == 'neg': return norm(bits, -x)
        if name == '~': return norm(bits, ~x)
        if name in ('/s', '%s', '/u', '%u'):
            if name[1] == 'u':
                x, y = u(x, bits), u(y, bits)
            if y == 0:
                raise ZeroDivisionError()
            q = cdiv(x, y)
            return norm(bits, q if name[0] == '/' else x - q * y)
        if name == '<<': return norm(bits, x << y)
        if name == '>>s': return x >> y
        if name == '>>u': return norm(bits, u(x, bits) >> y)
        return norm(bits, {'+': x + y, '-': x - y, '*': x * y, '&': x & y, '|': x | y, '^': x ^ y}[name])

    def ctrl_successors(self, n):
        out = []
        for user in self.users.get(n, []):
            name = self.label(user)[0]
            if name in ('If', 'Return', 'Region', 'Loop', 'True', 'False'):
                out.append(user)
        return out

    def run(self, args):
        cur, prev = self.start, None
        phis, memo = {}, {}
        for _ in range(MAX_STEPS):
            name = self.label(cur)[0]
            if name == 'Return':
                ins = self.inputs[cur]
                return self.value(ins[1], args, phis, memo) if len(ins) > 1 else None
            if name in ('Region', 'Loop') and prev is not None:
                k = self.inputs[cur].index(prev)
                new = {}
                for user in self.users.get(cur, []):
                    if self.label(user)[0] == 'Phi' and self.inputs[user][0] == cur:
                        new[user] = self.value(self.inputs[user][k + 1], args, phis, memo)
                phis.update(new)
                memo = {}
            succ = self.ctrl_successors(cur)
            if name == 'If':
                c = self.value(self.inputs[cur][1], args, phis, memo)
                want = 'True' if c != 0 else 'False'
                succ = [s for s in succ if self.label(s)[0] == want]
            if len(succ) != 1:
                raise RuntimeError('bad control at %s (%s): %s' % (cur, name, succ))
            prev, cur = cur, succ[0]
        raise RuntimeError('graph interpreter: too many steps')

# ---------------------------------------------------------------- driver

def main():
    total = int(sys.argv[1]) if len(sys.argv) > 1 else 200
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else random.randrange(2**32)
    rng = random.Random(seed)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    xcc = os.environ.get('XCC', os.path.join(root, 'xcc'))
    cc = os.environ.get('CC', 'cc')
    compared = skipped = 0
    ret_types = ['int', 'long', 'unsigned int', 'short', 'unsigned long long']

    with tempfile.TemporaryDirectory() as tmp:
        done = 0
        while done < total:
            funcs, src = [], []
            while len(funcs) < min(FUNCS_PER_FILE, total - done):
                g = Gen(rng)
                body = g.stmts(rng.randint(2, 8), 0)
                ret = rng.choice(ret_types)
                result = g.expr(3)
                if not valid(body + [('assign', 'a', result)], {'a': 'int', 'b': 'int'}):
                    continue
                i = len(funcs)
                funcs.append((body, result, ret))
                src.append('%s f%d(int a, int b)\n{' % (ret, i))
                src += c_stmts(body, 1)
                src.append('\treturn %s;\n}\n' % c_expr(result))
            done += len(funcs)
            funcs_c = os.path.join(tmp, 'funcs.c')
            with open(funcs_c, 'w') as f:
                f.write('\n'.join(src))

            harness = ['#include <stdio.h>', '#include "funcs.c"', 'int main(void)', '{']
            for i, (body, result, ret) in enumerate(funcs):
                for _ in range(ARGS_PER_FUNC):
                    a, b = rng.randint(-20, 20), rng.randint(-20, 20)
                    try:
                        reference((body, result), ret, a, b)
                    except UB:
                        skipped += 1
                        continue
                    harness.append('\tprintf("%d %d %d %%lld\\n", (long long)f%d(%d, %d));' % (i, a, b, i, a, b))
            harness.append('\treturn 0;\n}')
            harness_c = os.path.join(tmp, 'harness.c')
            with open(harness_c, 'w') as f:
                f.write('\n'.join(harness))

            exe = os.path.join(tmp, 'harness')
            subprocess.run([cc, '-w', '-O0', harness_c, '-o', exe], check=True)
            oracle = subprocess.run([exe], check=True, capture_output=True, text=True).stdout

            out = subprocess.run([xcc, '-w', funcs_c], capture_output=True, text=True)
            if out.returncode != 0:
                keep = os.path.join(os.getcwd(), 'fuzz-failure.c')
                with open(keep, 'w') as f:
                    f.write('\n'.join(src))
                print('xcc failed with status %d (seed %d), input saved as %s:\n%s'
                      % (out.returncode, seed, keep, out.stderr[:3000]))
                return 1
            graphs = parse_dot(out.stdout)

            for line in oracle.splitlines():
                i, a, b, expect = map(int, line.split())
                ret = funcs[i][2]
                bits = INT_TYPES[ret][0]
                nodes, inputs = graphs['f%d' % i]
                try:
                    got = Graph(nodes, inputs).run([a, b])
                    got_n = got & ((1 << bits) - 1)
                except (ZeroDivisionError, RuntimeError) as exc:
                    got, got_n = 'error: %s' % exc, None
                compared += 1
                if got_n != expect & ((1 << bits) - 1):
                    text = '\n'.join(src)
                    start = text.index('f%d(int a, int b)\n' % i)
                    start = text.rindex('\n', 0, start) + 1 if '\n' in text[:start] else 0
                    print('MISMATCH (seed %d): f%d(%d, %d): gcc %d, xcc graph %s' % (seed, i, a, b, expect, got))
                    print(text[start:text.index('\n}\n', start) + 2])
                    return 1

    print('fuzz.py: %d functions, %d evaluations match gcc (%d UB samples skipped), seed %d'
          % (total, compared, skipped, seed))
    return 0

if __name__ == '__main__':
    sys.exit(main())
