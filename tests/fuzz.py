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
# The struct type every generated file declares, and its members.
STRUCT_DECL = 'struct S { int a; long b; char c; };'
MEMBERS = [('a', 'int'), ('b', 'long'), ('c', 'char')]
MEMBER_TYPE = dict(MEMBERS)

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
    def __init__(self, rng, globals_=(), callees=()):
        self.rng = rng
        # Scope entries: (name, kind) where kind is a scalar type, 'arr:K', 'ptr' or 'struct'.
        self.scopes = [list(globals_), [('a', 'int'), ('b', 'int')]]
        self.callees = list(callees)  # (name, return type) of earlier functions
        self.names = 0
        self.loop_depth = 0
        self.switch_depth = 0
        self.protected = set()  # loop counters: never assigned by the body
        self.labels = []        # goto targets in scope: labels of enclosing gblock/gloop

    def visible_all(self):
        seen = {}
        for scope in self.scopes:
            for name, t in scope:
                seen[name] = t
        seen.pop(getattr(self, 'hidden', None), None)
        return seen

    def visible(self):
        return {n: t for n, t in self.visible_all().items() if t in INT_TYPES or t == 'double'}

    def of_kind(self, prefix):
        return [(n, t) for n, t in self.visible_all().items() if t.startswith(prefix)]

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
            j = r.random()
            if j < 0.3:
                return self.constant()
            arrays, ptrs, structs = self.of_kind('arr'), self.of_kind('ptr'), self.of_kind('struct')
            if j < 0.4 and arrays:
                name, t = r.choice(arrays)
                return ('idx', name, int(t[4:]), self.expr(depth - 1))
            if j < 0.47 and ptrs:
                return ('deref', r.choice(ptrs)[0])
            if j < 0.55 and structs:
                return ('member', r.choice(structs)[0], r.choice(MEMBERS)[0])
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

    def fresh(self):
        self.names += 1
        return 'm%d' % self.names

    def counter(self):
        self.names += 1
        return 'i%d' % self.names

    def goto_stmt(self, depth):
        """goto: exits (a label after a block), restarts (a label before it), Duff's device."""
        r = self.rng
        k = r.random()
        if k < 0.35 and self.labels:
            label, guard = r.choice(self.labels)
            cond = self.expr(1)
            if guard:  # a restart: bounded by the counter
                cond = ('bin', '&&', ('bin', '<', ('var', guard[0], 'int'), ('const', guard[1], 'int')), cond)
            return ('goto', label, cond)
        if depth >= 3:
            return None
        if k < 0.6:
            self.names += 1
            label = 'L%d' % self.names
            self.labels.append((label, None))
            body = self.block(r.randint(1, 4), depth + 1)
            self.labels.pop()
            return ('gblock', label, body)
        sel = self.expr(2)  # evaluated before the counter is declared
        c = self.counter()
        self.protected.add(c)
        self.scopes.append([(c, 'int')])
        if k < 0.85:
            self.names += 1
            label = 'L%d' % self.names
            n = r.randint(1, 4)
            self.labels.append((label, (c, n)))
            body = self.block(r.randint(1, 3), depth + 1)
            self.labels.pop()
            result = ('gloop', label, c, n, body)
        else:
            self.loop_depth += 1
            bodies = []
            for v in r.sample(range(-1, 5), r.randint(2, 4)):
                bodies.append((v, self.block(r.randint(0, 2), depth + 1)))
            self.loop_depth -= 1
            result = ('duff', sel, c, r.randint(1, 3), bodies)
        self.scopes.pop()
        self.protected.discard(c)
        return result

    def stmts(self, n, depth):
        r = self.rng
        out = []
        for _ in range(n):
            if r.random() < 0.08:
                st = self.goto_stmt(depth)
                if st:
                    out.append(st)
                continue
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
                # dense ranges (jump tables), sparse ones (searches), few (chains)
                pool = range(-2, 12) if r.random() < 0.6 else [-1000, -7, -3, 0, 1, 2, 5, 9, 33, 100, 255, 4096]
                values = r.sample(pool, r.randint(1, 9))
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
            elif k < 0.90:
                name, n = self.fresh(), r.randint(2, 4)
                inits = [self.expr(2) for _ in range(r.randint(0, n))]
                self.scopes[-1].append((name, 'arr:%d' % n))
                out.append(('arrdecl', name, n, inits))
            elif k < 0.92 and self.of_kind('arr'):
                name, t = r.choice(self.of_kind('arr'))
                out.append(('arrstore', name, int(t[4:]), self.expr(2), self.expr(2)))
            elif k < 0.935:
                targets = [(n, t) for n, t in self.visible().items() if t == 'int' and n not in self.protected]
                if targets:
                    name = self.fresh()
                    self.scopes[-1].append((name, 'ptr'))
                    out.append(('ptrdecl', name, r.choice(targets)[0]))
            elif k < 0.95 and self.of_kind('ptr'):
                out.append(('ptrstore', r.choice(self.of_kind('ptr'))[0], self.expr(2)))
            elif k < 0.965:
                name = self.fresh()
                inits = [self.expr(2) for _ in range(r.randint(0, 3))]
                self.scopes[-1].append((name, 'struct'))
                out.append(('structdecl', name, inits))
            elif k < 0.98 and self.of_kind('struct'):
                structs = self.of_kind('struct')
                if len(structs) > 1 and r.random() < 0.3:
                    dst, src = r.sample(structs, 2)
                    out.append(('structcopy', dst[0], src[0]))
                else:
                    out.append(('memstore', r.choice(structs)[0], r.choice(MEMBERS)[0], self.expr(2)))
            elif k >= 0.99:
                out.append(('asm_barrier',))
            elif self.callees and self.assignable():
                target = r.choice(self.assignable())[0]
                callee = r.choice(self.callees)
                out.append(('call', target, callee[0], self.expr(1), self.expr(1)))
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
    if k == 'idx': return '%s[(unsigned)(%s) %% %d]' % (e[1], c_expr(e[3]), e[2])
    if k == 'deref': return '(*%s)' % e[1]
    if k == 'member': return '%s.%s' % (e[1], e[2])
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
        elif k == 'asm_barrier': out.append(pad + '__asm__ ("" ::: "memory");')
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
        elif k == 'arrdecl':
            out.append('%sint %s[%d] = { %s };' % (pad, s[1], s[2], ', '.join(c_expr(e) for e in s[3])))
        elif k == 'arrstore':
            out.append('%s%s[(unsigned)(%s) %% %d] = %s;' % (pad, s[1], c_expr(s[3]), s[2], c_expr(s[4])))
        elif k == 'ptrdecl':
            out.append('%sint *%s = &%s;' % (pad, s[1], s[2]))
        elif k == 'ptrstore':
            out.append('%s*%s = %s;' % (pad, s[1], c_expr(s[2])))
        elif k == 'structdecl':
            out.append('%sstruct S %s = { %s };' % (pad, s[1], ', '.join(c_expr(e) for e in s[2])))
        elif k == 'memstore':
            out.append('%s%s.%s = %s;' % (pad, s[1], s[2], c_expr(s[3])))
        elif k == 'structcopy':
            out.append('%s%s = %s;' % (pad, s[1], s[2]))
        elif k == 'call':
            out.append('%s%s = %s(%s, %s);' % (pad, s[1], s[2], c_expr(s[3]), c_expr(s[4])))
        elif k == 'goto':
            out.append('%sif (%s) goto %s;' % (pad, c_expr(s[2]), s[1]))
        elif k == 'gblock':
            out.append(pad + '{')
            out += c_stmts([s[2]], ind + 1)
            out.append('%s%s:;' % (pad, s[1]))
            out.append(pad + '}')
        elif k == 'gloop':
            _, label, c, n, body = s
            out.append('%s{ int %s = 0;' % (pad, c))
            out.append('%s%s: %s++;' % (pad, label, c))
            out += c_stmts([body], ind + 1)
            out.append('%s\tif (%s < %d) goto %s;' % (pad, c, n, label))
            out.append(pad + '}')
        elif k == 'duff':
            _, sel, c, n, bodies = s
            out.append('%s{ int %s = 0; switch (%s) {' % (pad, c, c_expr(sel)))
            for i, (v, body) in enumerate(bodies):
                out.append('%scase %d:%s' % (pad, v, ' do { %s++;' % c if i == 0 else ''))
                out += c_stmts([body], ind + 1)
            out.append('%s} while (%s < %d); } }' % (pad, c, n))
    return out

# ---------------------------------------------------------------- reference evaluator

class Break(Exception): pass
class Continue(Exception): pass
class Goto(Exception):
    def __init__(self, label):
        self.label = label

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

def find_scope(env, name):
    for scope in reversed(env):
        if name in scope:
            return scope
    raise KeyError(name)

def ev(e, env):
    """Returns (type, value)."""
    k = e[0]
    if k == 'const':
        t = e[2]
        return t, (float(e[1]) if t == 'double' else wrap(t, e[1]))
    if k == 'var':
        return lookup(env, e[1])
    if k == 'idx':
        t, i = ev(e[3], env)
        i = convert(i, t, 'unsigned int') % e[2]
        return 'int', lookup(env, e[1])[1][i]
    if k == 'deref':
        scope, name = lookup(env, e[1])[1]
        return scope[name]
    if k == 'member':
        return MEMBER_TYPE[e[2]], lookup(env, e[1])[1][e[2]]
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
    if k in ('idx', 'deref'): return 'int', None
    if k == 'member': return MEMBER_TYPE[e[2]], None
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
    if k in ('const', 'var', 'deref', 'member'): return True
    if k == 'idx': return check_types(e[3], env)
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
        if k == 'asm_barrier':
            continue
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
        elif k == 'arrdecl':
            vals = []
            for e in s[3]:
                t, v = ev(e, env)
                vals.append(convert(v, t, 'int'))
            env[-1][s[1]] = ('arr', vals + [0] * (s[2] - len(vals)))
        elif k == 'arrstore':
            t, i = ev(s[3], env)
            i = convert(i, t, 'unsigned int') % s[2]
            t, v = ev(s[4], env)
            lookup(env, s[1])[1][i] = convert(v, t, 'int')
        elif k == 'ptrdecl':
            env[-1][s[1]] = ('ptr', (find_scope(env, s[2]), s[2]))
        elif k == 'ptrstore':
            scope, name = lookup(env, s[1])[1]
            t, v = ev(s[2], env)
            scope[name] = ('int', convert(v, t, 'int'))
        elif k == 'structdecl':
            vals = {m: 0 for m, _ in MEMBERS}
            for (m, mt), e in zip(MEMBERS, s[2]):
                t, v = ev(e, env)
                vals[m] = convert(v, t, mt)
            env[-1][s[1]] = ('struct', vals)
        elif k == 'memstore':
            t, v = ev(s[3], env)
            lookup(env, s[1])[1][s[2]] = convert(v, t, MEMBER_TYPE[s[2]])
        elif k == 'structcopy':
            find_scope(env, s[1])[s[1]] = ('struct', dict(lookup(env, s[2])[1]))
        elif k == 'goto':
            t, c = ev(s[2], env)
            if c != 0:
                raise Goto(s[1])
        elif k == 'gblock':
            try:
                run([s[2]], env)
            except Goto as g:
                if g.label != s[1]:
                    raise
        elif k == 'gloop':
            _, label, c, n, body = s
            env.append({c: ('int', 0)})
            try:
                while True:
                    store(env, c, lookup(env, c)[1] + 1)
                    try:
                        run([body], env)
                    except Goto as g:
                        if g.label != label:
                            raise
                        continue
                    if not lookup(env, c)[1] < n:
                        break
            finally:
                env.pop()
        elif k == 'duff':
            _, sel, c, n, bodies = s
            t, v = ev(sel, env)
            pt = promote(t)
            v = convert(v, t, pt)
            start = next((i for i, (cv, _) in enumerate(bodies) if wrap(pt, cv) == v), None)
            if start is not None:
                env.append({c: ('int', 0)})
                try:
                    if start == 0:
                        store(env, c, 1)
                    while True:
                        try:
                            for _, body in bodies[start:]:
                                run([body], env)
                        except Continue:
                            pass
                        except Break:
                            break
                        if not lookup(env, c)[1] < n:
                            break
                        start = 0
                        store(env, c, lookup(env, c)[1] + 1)
                finally:
                    env.pop()
        elif k == 'call':
            ta, a = ev(s[3], env)
            tb, b = ev(s[4], env)
            func, ret = FUNCS[s[2]]
            r = reference(func, ret, convert(a, ta, 'int'), convert(b, tb, 'int'), env[0])
            vt = lookup(env, s[1])[0]
            store(env, s[1], convert(r, ret, vt))

FUNCS = {}  # name -> ((stmts, result), return type), for calls

def reference(func, ret, a, b, globals_):
    stmts, result = func
    env = [globals_, {'a': ('int', a), 'b': ('int', b)}]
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
                     'switch': [s[1]] if k == 'switch' else [], 'jump': [s[2]] if k == 'jump' else [],
                     'arrdecl': list(s[3]) if k == 'arrdecl' else [], 'arrstore': list(s[3:5]) if k == 'arrstore' else [],
                     'ptrstore': [s[2]] if k == 'ptrstore' else [], 'structdecl': list(s[2]) if k == 'structdecl' else [],
                     'memstore': [s[3]] if k == 'memstore' else [], 'call': list(s[3:5]) if k == 'call' else [],
                     'goto': [s[2]] if k == 'goto' else [], 'duff': [s[1]] if k == 'duff' else []}.get(k, [])
            for e in exprs:
                if not check_types(e, env):
                    return False
            if k == 'compound':
                vt = lookup(env, s[1])[0]
                if is_float(vt) and s[2] in ('%', '&', '|', '^', '<<', '>>'):
                    return False
                if s[2] in ('%', '&', '|', '^', '<<', '>>') and is_float(types_of(s[3], env)[0]):
                    return False
            if k in ('switch', 'duff') and is_float(types_of(s[1], env)[0]):
                return False
            if k == 'gblock' and not walk([s[2]]):
                return False
            if k in ('gloop', 'duff'):
                scopes.append({s[2]: 'int'})
                ok = walk([s[4]]) if k == 'gloop' else all(walk([b]) for _, b in s[4])
                scopes.pop()
                if not ok: return False
            if k == 'decl':
                scopes[-1][s[1]] = s[2]
            if k in ('arrdecl', 'ptrdecl', 'structdecl'):
                scopes[-1][s[1]] = {'arrdecl': 'arr', 'ptrdecl': 'ptr', 'structdecl': 'struct'}[k]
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
    """Functions: name -> (labels, inputs); globals: name -> (size, bytes, relocs)."""
    funcs, globs, cur = {}, {}, None
    for line in text.splitlines():
        m = re.match(r'label="([\w.]+)";', line)
        if m:
            cur = funcs.setdefault(m.group(1), ({}, {}))
            continue
        m = re.match(r'g\d+ \[shape=note label="(?:static |thread_local |const )*([\w.]+): (\d+) bytes, align \d+(.*)"\]$', line)
        if m:
            parts = m.group(3).split('\\n')[1:]
            data = bytearray(int(m.group(2)))
            relocs = []
            for part in parts:
                if part == 'zero':
                    continue
                r = re.match(r'\+(\d+): &([\w.]+)([+-]\d+)', part)
                if r:
                    relocs.append((int(r.group(1)), r.group(2), int(r.group(3))))
                else:
                    data[:len(part.split())] = bytes(int(x, 16) for x in part.split())
            globs[m.group(1)] = (int(m.group(2)), data, relocs)
            continue
        m = re.match(r'(f\d+_\d+) \[.*label="([^"]*)"\]', line)
        if m:
            cur[0][m.group(1)] = m.group(2)
            continue
        m = re.match(r'(f\d+_\d+) -> (f\d+_\d+)', line)
        if m:
            cur[1].setdefault(m.group(1), []).append(m.group(2))
    return funcs, globs

def f32(x):
    return struct.unpack('f', struct.pack('f', x))[0] if math.isfinite(x) else x

def norm(bits, v):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v

def split(label):
    """'+:i32' -> ('+', 'i', 32); 'Store:mem' -> ('Store', 'm', 0); 'Start' -> ('Start', None, 0)."""
    if ':' in label:
        name, ty = label.rsplit(':', 1)
        if ty == 'mem':
            return name, 'm', 0
        return name, ty[0], int(ty[1:])
    return label, None, 0

class Memory:
    """A persistent memory state: writes layered on a parent state."""
    __slots__ = ('parent', 'writes')
    def __init__(self, parent, writes):
        self.parent, self.writes = parent, writes
    def read(self, addr):
        m = self
        while m is not None:
            if addr in m.writes:
                return m.writes[addr]
            m = m.parent
        return 0

class Program:
    def __init__(self, funcs, globs):
        self.funcs = funcs
        self.addr = {}       # symbol -> address
        self.names = {}      # address -> function name
        base = 0x10000
        for name, (size, data, relocs) in globs.items():
            self.addr[name] = base
            base += (size + 15) // 16 * 16 + 16
        for name in funcs:
            self.addr[name] = base
            self.names[base] = name
            base += 16
        writes = {}
        for name, (size, data, relocs) in globs.items():
            for i, byte in enumerate(data):
                writes[self.addr[name] + i] = byte
            for off, sym, add in relocs:
                v = (self.addr[sym] + add) & ((1 << 64) - 1)
                for i in range(8):
                    writes[self.addr[name] + off + i] = (v >> (8 * i)) & 0xff
        self.initial = Memory(None, writes)
        self.stack = 1 << 40
        self.depth = 0
        self.va_frames = []  # arguments of the calls that ran va_start

    def call(self, name, args, mem):
        self.depth += 1
        if self.depth > 50:
            raise RuntimeError('call depth')
        try:
            return Graph(self, *self.funcs[name]).run(args, mem)
        finally:
            self.depth -= 1

def to_bytes(v, kind, bits):
    if kind == 'f':
        raw = struct.pack('<f' if bits == 32 else '<d', v)
    else:
        raw = (v & ((1 << bits) - 1)).to_bytes(bits // 8, 'little')
    return raw

def from_bytes(raw, kind, bits):
    if kind == 'f':
        return struct.unpack('<f' if bits == 32 else '<d', bytes(raw))[0]
    return norm(bits, int.from_bytes(bytes(raw), 'little'))

class Graph:
    def __init__(self, program, nodes, inputs):
        self.prog, self.nodes, self.inputs = program, nodes, inputs
        self.users = {}
        for n, ins in inputs.items():
            for i in ins:
                self.users.setdefault(i, []).append(n)
        self.start = next(n for n, l in nodes.items() if l == 'Start')
        self.slots = {}
        self.calls = {}
        self.allocas = {}

    def label(self, n):
        return split(self.nodes[n])

    def slot_addr(self, n):
        if n not in self.slots:
            size = int(re.search(r'\[(\d+)\]', self.nodes[n]).group(1))
            self.slots[n] = self.prog.stack
            self.prog.stack += (size + 15) // 16 * 16 + 16
        return self.slots[n]

    def value(self, n, args, phis, memo):
        if n in memo:
            return memo[n]
        name, kind, bits = self.label(n)
        ins = self.inputs.get(n, [])
        if name.startswith('#'):
            v = float(name[1:]) if kind == 'f' else int(name[1:])
        elif name.startswith('Param '):
            v = norm(bits, args[int(name[6:])])
        elif name.startswith('Slot '):
            v = self.slot_addr(n)
        elif name.startswith('&') and len(name) > 1:
            v = self.prog.addr[name[1:]]
        elif name == 'Phi':
            v = phis[n]
        elif name.startswith('Proj '):
            idx = int(name[5:])
            src = ins[0]
            sname = self.label(src)[0]
            if sname == 'Start':
                v = self.entry_mem
            elif sname == 'Call':
                v = self.calls[src][idx]
            elif sname == 'Asm':
                # Generated assembly statements are empty compiler barriers.
                assert idx == 0
                v = self.value(self.inputs[src][1], args, phis, memo)
            elif sname == 'Alloca':
                mem = self.value(self.inputs[src][1], args, phis, memo)
                if idx == 0:
                    v = mem
                else:
                    size = self.value(self.inputs[src][2], args, phis, memo)
                    key = (src, id(mem), size)  # one object per execution (memory state) of the Alloca
                    if key not in self.allocas:
                        self.allocas[key] = (self.prog.stack, mem)  # keep `mem` alive: its id stays unique
                        self.prog.stack += (size + 15) // 16 * 16 + 16
                    v = self.allocas[key][0]
            elif sname == 'StackSave':
                v = self.value(self.inputs[src][1], args, phis, memo) if idx == 0 else 0
            elif sname == 'VaArg':
                # The va_list holds the frame that started it and the index of the next argument.
                mem = self.value(self.inputs[src][1], args, phis, memo)
                ap = self.value(self.inputs[src][2], args, phis, memo) & ((1 << 64) - 1)
                cursor = from_bytes([mem.read(ap + i) for i in range(8)], 'i', 64)
                if idx == 0:
                    v = Memory(mem, {ap + i: b for i, b in enumerate(to_bytes(cursor + 1, 'i', 64))})
                else:
                    a = self.prog.va_frames[cursor >> 32][cursor & 0xffffffff]
                    v = float(a) if kind == 'f' else norm(bits, int(a))
            else:  # volatile load
                if idx == 0:
                    v = self.value(self.inputs[src][1], args, phis, memo)
                else:
                    mem = self.value(self.inputs[src][1], args, phis, memo)
                    addr = self.value(self.inputs[src][2], args, phis, memo)
                    v = from_bytes([mem.read(addr + i) for i in range(bits // 8)], kind, bits)
        elif name == 'Load':
            mem = self.value(ins[1], args, phis, memo)
            addr = self.value(ins[2], args, phis, memo) & ((1 << 64) - 1)
            v = from_bytes([mem.read(addr + i) for i in range(bits // 8)], kind, bits)
        elif name in ('Store', 'Store volatile'):
            mem = self.value(ins[1], args, phis, memo)
            addr = self.value(ins[2], args, phis, memo) & ((1 << 64) - 1)
            vk, vb = self.label(ins[3])[1:]
            raw = to_bytes(self.value(ins[3], args, phis, memo), vk, vb)
            v = Memory(mem, {addr + i: b for i, b in enumerate(raw)})
        elif name == 'Copy':
            mem = self.value(ins[1], args, phis, memo)
            dst = self.value(ins[2], args, phis, memo) & ((1 << 64) - 1)
            src = self.value(ins[3], args, phis, memo) & ((1 << 64) - 1)
            size = self.value(ins[4], args, phis, memo)
            v = Memory(mem, {dst + i: mem.read(src + i) for i in range(size)})
        elif name == 'StackRestore':
            v = self.value(ins[1], args, phis, memo)
        elif name == 'VaStart':
            mem = self.value(ins[1], args, phis, memo)
            ap = self.value(ins[2], args, phis, memo) & ((1 << 64) - 1)
            named = self.value(ins[3], args, phis, memo)
            self.prog.va_frames.append(args)
            cursor = (len(self.prog.va_frames) - 1) << 32 | named
            v = Memory(mem, {ap + i: b for i, b in enumerate(to_bytes(cursor, 'i', 64))})
        elif name == 'Clear':
            mem = self.value(ins[1], args, phis, memo)
            dst = self.value(ins[2], args, phis, memo) & ((1 << 64) - 1)
            size = self.value(ins[3], args, phis, memo)
            v = Memory(mem, {dst + i: 0 for i in range(size)})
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
            name = self.label(user)[0].split()[0]
            if name in ('If', 'JumpTable', 'Return', 'Trap', 'Region', 'Loop', 'True', 'False', 'Target', 'Call') or self.nodes[user] == 'Proj 0':
                if name == 'Call' and self.inputs[user][0] != n:
                    continue
                out.append(user)
        return out

    def run(self, args, mem):
        self.entry_mem = mem
        cur, prev = self.start, None
        phis, memo = {}, {}
        for _ in range(MAX_STEPS):
            name = self.label(cur)[0].split()[0]
            if name == 'Return':
                ins = self.inputs[cur]
                rmem = self.value(ins[1], args, phis, memo)
                rv = self.value(ins[2], args, phis, memo) if len(ins) > 2 else None
                return rv, rmem
            if name == 'Trap':
                raise RuntimeError('reached a trap')
            if name == 'Call':
                ins = self.inputs[cur]
                cmem = self.value(ins[1], args, phis, memo)
                callee = self.prog.names[self.value(ins[2], args, phis, memo) & ((1 << 64) - 1)]
                cargs = [self.value(i, args, phis, memo) for i in ins[4:]]  # ins[3] is the signature
                rv, rmem = self.prog.call(callee, cargs, cmem)
                self.calls[cur] = {1: rmem, 2: rv}
                memo = {}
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
            elif name == 'JumpTable':
                # "JumpTable t0 t1 ...": entry i goes to the CProj "Target t_i"
                entries = self.nodes[cur].split()[1:]
                i = self.value(self.inputs[cur][1], args, phis, memo)
                if not 0 <= i < len(entries):
                    raise RuntimeError('jump table index %d out of range at %s' % (i, cur))
                want = 'Target ' + entries[i]
                succ = [s for s in succ if self.nodes[s] == want]
            if len(succ) != 1:
                raise RuntimeError('bad control at %s (%s): %s' % (cur, name, succ))
            prev, cur = cur, succ[0]
        raise RuntimeError('graph interpreter: too many steps')

# ---------------------------------------------------------------- driver

def fuzz_vector_pairs(tmp, xcc, cc, rng, total):
    """Compare straight-line pairs, including displacements that create dependencies."""
    src = ['#include <stdio.h>']
    calls = []
    for i in range(min(total, FUNCS_PER_FILE)):
        offset = rng.randrange(6)
        expr = 'p[{j}]'
        for _ in range(rng.randrange(1, 5)):
            op = rng.choice(['+', '-', '*', '/'])
            expr = '(' + expr + op + rng.choice(['k', '0.75', '1.25']) + ')'
        src.append('void pair%d(double *p, double k) {' % i)
        for j in range(2):
            src.append('p[%d] = %s;' % (offset + j, expr.format(j=j + 2)))
        src.append('}')
        calls.extend(['{ double p[] = { 2,-1,3,-5,4,8,9 };',
                      'pair%d(p, 1.5);' % i,
                      'for (int j=0; j<7; j++) printf("%a\\n", p[j]); }'])
    src += ['int main(void) {'] + calls + ['return 0; }']
    path = os.path.join(tmp, 'pairs.c')
    with open(path, 'w') as f:
        f.write('\n'.join(src))
    outputs = []
    for compiler in (cc, xcc):
        exe = os.path.join(tmp, 'pairs')
        subprocess.run([compiler, '-fno-inline', path, '-o', exe], check=True)
        outputs.append(subprocess.check_output([exe]))
    if outputs[0] != outputs[1]:
        print('vector pair mismatch:\n' + '\n'.join(src))
        return False
    return True


def fuzz_slices(tmp, xcc, rng, total, native):
    """Generate in-bounds subslices of arrays and check their pointer and length."""
    cases = []
    source = []
    for i in range(min(total, FUNCS_PER_FILE)):
        values = [rng.randrange(1, 100) for _ in range(rng.randint(1, 12))]
        low = rng.randrange(len(values))
        high = rng.randint(low + 1, len(values))
        index = rng.randrange(high - low)
        new = rng.randrange(1, 100)
        cases.append((low, index, (high - low) * 100 + new))
        source.extend([
            'int slice%d(int low, int index) {' % i,
            '    int array[] = { %s };' % ', '.join(map(str, values)),
            '    [](int) full = array;',
            '    [](int) part = full[low:%d];' % high,
            '    part[index] = %d;' % new,
            '    return part.len * 100 + array[low + index];',
            '}',
        ])
    if native:
        source.append('int main(void) {')
        source.extend('    if (slice%d(%d, %d) != %d) return %d;'
                      % (i, low, index, expect, i + 1)
                      for i, (low, index, expect) in enumerate(cases))
        source.append('    return 0; }')
    src = os.path.join(tmp, 'slices.xc')
    exe = os.path.join(tmp, 'slices')
    with open(src, 'w') as f:
        f.write('\n'.join(source) + '\n')
    try:
        if native:
            subprocess.run([xcc, src, '-o', exe], check=True)
            subprocess.run([exe], check=True, timeout=20)
        else:
            out = subprocess.run([xcc, '--dot', src], check=True, capture_output=True, text=True)
            program = Program(*parse_dot(out.stdout))
            for i, (low, index, expect) in enumerate(cases):
                got, _ = program.call('slice%d' % i, [low, index], program.initial)
                if got != expect:
                    raise RuntimeError('slice%d(%d, %d): expected %d, got %d' % (i, low, index, expect, got))
    except (subprocess.SubprocessError, RuntimeError) as exc:
        print('slice fuzz failed: %s\n%s' % (exc, '\n'.join(source)))
        return False
    return True


def fuzz_atomics(tmp, xcc, rng, total, riscv):
    """Check native atomic arithmetic, subword isolation, and compare exchange."""
    source = ['#include <stdatomic.h>',
              '#if defined(__riscv) && !defined(__riscv_atomic)',
              'int main(void) { return 0; }', '#else']
    operators = [('add', lambda x, y: x + y), ('sub', lambda x, y: x - y),
                 ('and', lambda x, y: x & y), ('or', lambda x, y: x | y),
                 ('xor', lambda x, y: x ^ y), ('nand', lambda x, y: ~(x & y))]
    types = [('unsigned char', 8), ('unsigned short', 16), ('unsigned', 32), ('unsigned long', 64)]
    for i in range(min(total, FUNCS_PER_FILE)):
        ty, bits = rng.choice(types)
        mask = (1 << bits) - 1
        vals = [rng.randrange(mask + 1) for _ in range(3)]
        source += ['static int atomic%d(void) {' % i,
                   '    _Alignas(8) _Atomic(%s) cells[3] = { %dULL, %dULL, %dULL };' % (ty, *vals)]
        for _ in range(8):
            op, apply = rng.choice(operators)
            operand = rng.randrange(mask + 1)
            next_ = apply(vals[1], operand) & mask
            if rng.randrange(2):
                source.append('    if (__atomic_fetch_%s(&cells[1], %dULL, 0) != %dULL) return 0;'
                              % (op, operand, vals[1]))
            else:
                source.append('    if (__atomic_%s_fetch(&cells[1], %dULL, 5) != %dULL) return 0;'
                              % (op, operand, next_))
            vals[1] = next_
        source += ['    %s expected = %dULL;' % (ty, vals[1] ^ 1),
                   '    if (atomic_compare_exchange_weak(&cells[1], &expected, 99)) return 0;',
                   '    if (expected != %dULL) return 0;' % vals[1],
                   '    if (!atomic_compare_exchange_strong(&cells[1], &expected, 99)) return 0;',
                   '    return cells[0] == %dULL && cells[1] == 99 && cells[2] == %dULL;' % (vals[0], vals[2]),
                   '}']
    source += ['int main(void) {'] + ['    if (!atomic%d()) return %d;' % (i, i+1)
                                     for i in range(min(total, FUNCS_PER_FILE))] + ['    return 0; }', '#endif']
    path, exe = os.path.join(tmp, 'atomics.c'), os.path.join(tmp, 'atomics')
    with open(path, 'w') as f:
        f.write('\n'.join(source) + '\n')
    flags, runner = [], []
    if riscv:
        arch = os.environ.get('XCC_RISCV_ARCH', 'rva23u64')
        cpu = os.environ.get('XCC_RISCV_CPU', 'rva23u64')
        flags = ['--target=riscv64-linux', '-march=' + arch,
                 os.path.join(os.path.dirname(os.path.abspath(__file__)), 'riscv', 'start.S')]
        runner = [os.environ.get('QEMU_RISCV64', 'qemu-riscv64'), '-cpu', cpu]
    subprocess.run([xcc, *flags, path, '-o', exe], check=True)
    result = subprocess.run([*runner, exe], timeout=20)
    if result.returncode:
        print('atomic fuzz failed with status %d:\n%s' % (result.returncode, '\n'.join(source)))
        return False
    return True


def riscv_case(tmp, xcc, funcs_c, oracle, globals_, funcs):
    """Run the host oracle's defined cases in a libc-free RV64 executable."""
    startup = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'riscv', 'start.S')
    harness = ['extern %s %s;' % (t, name) for name, t, _ in globals_]
    harness += ['%s f%d(int a, int b);' % (ret, i) for i, (_, _, ret) in enumerate(funcs)]
    harness.append('int main(void) {')
    lines = oracle.splitlines()
    assert len(lines) < 255
    for index, line in enumerate(lines, 1):
        i, a, b, expect = map(int, line.split())
        harness += ['%s = %d;' % (name, value) for name, _, value in globals_]
        expected = expect & ((1 << 64) - 1)
        harness.append('if ((unsigned long long)(long long)f%d(%d, %d) != %dULL) return %d;'
                       % (i, a, b, expected, index))
    harness.append('return 0; }')
    path, exe = os.path.join(tmp, 'riscv.c'), os.path.join(tmp, 'riscv')
    with open(path, 'w') as f:
        f.write('\n'.join(harness))
    arch = os.environ.get('XCC_RISCV_ARCH', 'rva23u64')
    project = [xcc, '--target=riscv64-linux', '-march=' + arch, '-w', path, funcs_c, startup, '-o', exe]
    subprocess.run(project, check=True)
    qemu = os.environ.get('QEMU_RISCV64', 'qemu-riscv64')
    cpu = os.environ.get('XCC_RISCV_CPU', 'rva23u64')
    run = subprocess.run([qemu, '-cpu', cpu, exe], timeout=20)
    if run.returncode:
        index = run.returncode - 1
        case = lines[index] if 0 <= index < len(lines) else 'signal or emulator failure'
        print('RV64 mismatch, status %d, case %s' % (run.returncode, case))
        return -1
    return len(lines)


def main():
    native = '--native' in sys.argv
    riscv = '--riscv' in sys.argv
    argv = [a for a in sys.argv if a not in ('--native', '--riscv')]
    total = int(argv[1]) if len(argv) > 1 else 200
    seed = int(argv[2]) if len(argv) > 2 else random.randrange(2**32)
    rng = random.Random(seed)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    xcc = os.environ.get('XCC', os.path.join(root, 'xcc'))
    cc = os.environ.get('CC', 'cc')
    compared = skipped = 0
    ret_types = ['int', 'long', 'unsigned int', 'short', 'unsigned long long']

    with tempfile.TemporaryDirectory() as tmp:
        done = 0
        while done < total:
            funcs, src = [], [STRUCT_DECL]
            # Globals of this file: (name, type, initial value).
            gvars = [('g%d' % k, rng.choice(['int', 'long', 'unsigned int', 'char']), rng.randint(-50, 50))
                     for k in range(rng.randint(0, 3))]
            for name, t, v in gvars:
                src.append('%s %s = %d;' % (t, name, v))
            gtypes = {name: t for name, t, v in gvars}
            FUNCS.clear()
            while len(funcs) < min(FUNCS_PER_FILE, total - done):
                i = len(funcs)
                callees = [('f%d' % j, funcs[j][2]) for j in range(max(0, i - 5), i)]
                g = Gen(rng, list(gtypes.items()), callees)
                body = g.stmts(rng.randint(2, 8), 0)
                ret = rng.choice(ret_types)
                result = g.expr(3)
                env_types = dict(gtypes)
                env_types.update({'a': 'int', 'b': 'int'})
                if not valid(body + [('assign', 'a', result)], env_types):
                    continue
                funcs.append((body, result, ret))
                FUNCS['f%d' % i] = ((body, result), ret)
                src.append('%s f%d(int a, int b)\n{' % (ret, i))
                src += c_stmts(body, 1)
                src.append('\treturn %s;\n}\n' % c_expr(result))
            done += len(funcs)
            funcs_c = os.path.join(tmp, 'funcs.c')
            with open(funcs_c, 'w') as f:
                f.write('\n'.join(src))

            harness = ['#include <stdio.h>', '#include "funcs.c"', 'static void reset(void)', '{']
            harness += ['\t%s = %d;' % (name, v) for name, t, v in gvars]
            harness += ['}', 'int main(void)', '{']
            for i, (body, result, ret) in enumerate(funcs):
                for _ in range(ARGS_PER_FUNC):
                    a, b = rng.randint(-20, 20), rng.randint(-20, 20)
                    gl = {name: (t, wrap(t, v)) for name, t, v in gvars}
                    try:
                        reference((body, result), ret, a, b, gl)
                    except (UB, RecursionError):
                        skipped += 1
                        continue
                    harness.append('\treset();')
                    harness.append('\tprintf("%d %d %d %%lld\\n", (long long)f%d(%d, %d));' % (i, a, b, i, a, b))
            harness.append('\treturn 0;\n}')
            harness_c = os.path.join(tmp, 'harness.c')
            with open(harness_c, 'w') as f:
                f.write('\n'.join(harness))

            exe = os.path.join(tmp, 'harness')
            subprocess.run([cc, '-w', '-O0', harness_c, '-o', exe], check=True)
            oracle = subprocess.run([exe], check=True, capture_output=True, text=True).stdout

            if riscv:
                n = riscv_case(tmp, xcc, funcs_c, oracle, gvars, funcs)
                if n < 0:
                    with open('fuzz-failure.c', 'w') as f:
                        f.write('\n'.join(src))
                    print('RV64 seed %d, input saved as fuzz-failure.c' % seed)
                    return 1
                compared += n
                continue
            if native:
                # xcc's machine code: the functions as an object file, linked with the same harness.
                obj = os.path.join(tmp, 'funcs.o')
                out = subprocess.run([xcc, '-w', '-c', funcs_c, '-o', obj], capture_output=True, text=True)
                if out.returncode != 0:
                    keep = os.path.join(os.getcwd(), 'fuzz-failure.c')
                    with open(keep, 'w') as f:
                        f.write('\n'.join(src))
                    print('xcc failed with status %d (seed %d), input saved as %s:\n%s'
                          % (out.returncode, seed, keep, out.stderr[:3000]))
                    return 1
                hn = [STRUCT_DECL, '#include <stdio.h>']
                hn += ['extern %s %s;' % (t, name) for name, t, v in gvars]
                hn += ['%s f%d(int a, int b);' % (ret, i) for i, (body, result, ret) in enumerate(funcs)]
                rest = harness[2:]
                k = rest.index('int main(void)')
                rest = rest[:k + 2] + ['\tsetvbuf(stdout, NULL, _IONBF, 0); /* a crash keeps what was printed */'] + rest[k + 2:]
                hn += rest
                hn_c = os.path.join(tmp, 'native.c')
                with open(hn_c, 'w') as f:
                    f.write('\n'.join(hn))
                nexe = os.path.join(tmp, 'native')
                subprocess.run([cc, '-w', hn_c, obj, '-o', nexe], check=True)
                try:
                    got = subprocess.run([nexe], capture_output=True, text=True, timeout=20)
                    got_out = got.stdout  # (even after a crash: the output is unbuffered)
                except subprocess.TimeoutExpired:
                    got_out = None
                olines = oracle.splitlines()
                glines = got_out.splitlines() if got_out is not None else []
                for k, line in enumerate(olines):
                    compared += 1
                    if k < len(glines) and glines[k] == line:
                        continue
                    i, a, b, expect = map(int, line.split())
                    text = '\n'.join(src)
                    start = text.index('f%d(int a, int b)\n' % i)
                    start = text.rindex('\n', 0, start) + 1 if '\n' in text[:start] else 0
                    for name in ('funcs.c', 'native.c'):
                        with open(os.path.join(os.getcwd(), 'fuzz-' + name), 'w') as f:
                            f.write(open(os.path.join(tmp, name)).read())
                    print('MISMATCH (seed %d, native): f%d(%d, %d): gcc %d, xcc %s' % (seed, i, a, b, expect,
                          glines[k].split()[-1] if k < len(glines) else 'crashed (status %s)' % got.returncode))
                    print(text[start:text.index('\n}\n', start) + 2])
                    return 1
                continue
            out = subprocess.run([xcc, '--dot', '-w', funcs_c], capture_output=True, text=True)
            if out.returncode != 0:
                keep = os.path.join(os.getcwd(), 'fuzz-failure.c')
                with open(keep, 'w') as f:
                    f.write('\n'.join(src))
                print('xcc failed with status %d (seed %d), input saved as %s:\n%s'
                      % (out.returncode, seed, keep, out.stderr[:3000]))
                return 1
            graphs, globs = parse_dot(out.stdout)
            program = Program(graphs, globs)

            for line in oracle.splitlines():
                i, a, b, expect = map(int, line.split())
                ret = funcs[i][2]
                bits = INT_TYPES[ret][0]
                try:
                    got = program.call('f%d' % i, [a, b], program.initial)[0]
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

        if (native or riscv) and not fuzz_atomics(tmp, xcc, random.Random(seed), total, riscv):
            print('atomic fuzz seed %d' % seed)
            return 1
        if native and not riscv and not fuzz_vector_pairs(tmp, xcc, cc, random.Random(seed), total):
            print('vector pair fuzz seed %d' % seed)
            return 1
        if not riscv and not fuzz_slices(tmp, xcc, random.Random(seed), total, native):
            print('slice fuzz seed %d' % seed)
            return 1

    print('fuzz.py: %d functions, %d evaluations match gcc (%d UB samples skipped), seed %d'
          % (total, compared, skipped, seed))
    return 0

if __name__ == '__main__':
    sys.exit(main())
