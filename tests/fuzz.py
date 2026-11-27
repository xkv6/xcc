#!/usr/bin/env python3
"""
Differential fuzzer for the front end + optimizer.

Generates random straight-line C functions (parameters, declarations,
nested scopes with shadowing, assignments, compound assignments, ++/--),
then for random arguments compares:
  - GCC: the function compiled and run (the oracle), and
  - xcc: the optimized Sea of Nodes graph from xcc's dot output, evaluated here.
A Python reference evaluator skips argument sets that hit undefined
behaviour in C (int overflow, division by zero), where any result is allowed.

usage: tests/fuzz.py [programs=200] [seed]
"""
import os, random, re, subprocess, sys, tempfile

INT_MIN, INT_MAX = -2**31, 2**31 - 1
FUNCS_PER_FILE = 50
ARGS_PER_FUNC = 8

class UB(Exception):
    pass

def cdiv(a, b):
    q = abs(a) // abs(b)
    return q if (a < 0) == (b < 0) else -q

def check(v):
    if not INT_MIN <= v <= INT_MAX:
        raise UB()
    return v

def apply(op, x, y):
    if op == '+': return check(x + y)
    if op == '-': return check(x - y)
    if op == '*': return check(x * y)
    if y == 0 or (x == INT_MIN and y == -1):
        raise UB()
    return check(cdiv(x, y))

class Gen:
    def __init__(self, rng):
        self.rng = rng
        self.scopes = [['a', 'b']]
        self.names = 0

    def visible(self):
        return sorted({n for s in self.scopes for n in s} - {getattr(self, 'hidden', None)})

    def expr(self, depth):
        r = self.rng.random()
        if depth <= 0 or r < 0.3:
            if self.rng.random() < 0.4:
                return ('const', self.rng.choice([0, 1, -1, 2, 3, 5, 7, 10]))
            return ('var', self.rng.choice(self.visible()))
        if r < 0.4:
            return ('neg', self.expr(depth - 1))
        return ('bin', self.rng.choice('+-*/'), self.expr(depth - 1), self.expr(depth - 1))

    def new_name(self):
        # Reuse outer names sometimes to exercise shadowing.
        outer = [n for s in self.scopes[:-1] for n in s if n not in self.scopes[-1]]
        if outer and self.rng.random() < 0.3:
            return self.rng.choice(outer)
        self.names += 1
        return 'v%d' % self.names

    def stmts(self, n, depth):
        out = []
        for _ in range(n):
            r = self.rng.random()
            vis = self.visible()
            if r < 0.3:
                name = self.new_name()
                # The new variable is in scope in its own initializer (and
                # uninitialized there): keep it out of the expression.
                self.scopes[-1].append(name)
                hidden, self.hidden = getattr(self, 'hidden', None), name
                init = self.expr(3)
                self.hidden = hidden
                out.append(('decl', name, init))
            elif r < 0.5:
                out.append(('assign', self.rng.choice(vis), self.expr(3)))
            elif r < 0.65:
                out.append(('compound', self.rng.choice(vis), self.rng.choice('+-*/'), self.expr(2)))
            elif r < 0.75:
                out.append(('incdec', self.rng.choice(vis), self.rng.choice(['++', '--']), self.rng.random() < 0.5))
            elif r < 0.85 and len(vis) > 1:
                t, s = self.rng.sample(vis, 2)
                out.append(('assign_incdec', t, s, self.rng.choice(['++', '--']), self.rng.random() < 0.5))
            elif depth < 3:
                self.scopes.append([])
                out.append(('block', self.stmts(self.rng.randint(1, 4), depth + 1)))
                self.scopes.pop()
        return out

def c_expr(e):
    if e[0] == 'const': return str(e[1]) if e[1] >= 0 else '(%d)' % e[1]
    if e[0] == 'var': return e[1]
    if e[0] == 'neg': return '-(%s)' % c_expr(e[1])
    return '(%s %s %s)' % (c_expr(e[2]), e[1], c_expr(e[3]))

def c_stmts(stmts, indent):
    pad = '\t' * indent
    lines = []
    for s in stmts:
        k = s[0]
        if k == 'decl': lines.append('%sint %s = %s;' % (pad, s[1], c_expr(s[2])))
        elif k == 'assign': lines.append('%s%s = %s;' % (pad, s[1], c_expr(s[2])))
        elif k == 'compound': lines.append('%s%s %s= %s;' % (pad, s[1], s[2], c_expr(s[3])))
        elif k == 'incdec': lines.append(pad + (s[2] + s[1] if s[3] else s[1] + s[2]) + ';')
        elif k == 'assign_incdec':
            lines.append('%s%s = %s;' % (pad, s[1], s[3] + s[2] if s[4] else s[2] + s[3]))
        else:
            lines.append(pad + '{')
            lines += c_stmts(s[1], indent + 1)
            lines.append(pad + '}')
    return lines

def ev(e, env):
    if e[0] == 'const': return e[1]
    if e[0] == 'var': return lookup(env, e[1])
    if e[0] == 'neg': return check(-ev(e[1], env))
    return apply(e[1], ev(e[2], env), ev(e[3], env))

def lookup(env, name):
    for scope in reversed(env):
        if name in scope:
            return scope[name]
    raise KeyError(name)

def store(env, name, v):
    for scope in reversed(env):
        if name in scope:
            scope[name] = v
            return

def run(stmts, env):
    for s in stmts:
        k = s[0]
        if k == 'decl':
            v = ev(s[2], env)
            env[-1][s[1]] = v
        elif k == 'assign': store(env, s[1], ev(s[2], env))
        elif k == 'compound': store(env, s[1], apply(s[2], lookup(env, s[1]), ev(s[3], env)))
        elif k == 'incdec': store(env, s[1], check(lookup(env, s[1]) + (1 if s[2] == '++' else -1)))
        elif k == 'assign_incdec':
            old = lookup(env, s[2])
            new = check(old + (1 if s[3] == '++' else -1))
            store(env, s[2], new)
            store(env, s[1], new if s[4] else old)
        else:
            env.append({})
            run(s[1], env)
            env.pop()

def reference(func, a, b):
    stmts, ret = func
    env = [{'a': a, 'b': b}]
    run(stmts, env)
    return ev(ret, env)

def wrap64(v):
    return (v + 2**63) % 2**64 - 2**63

def eval_graph(nodes, inputs, ret, args):
    memo = {}
    def go(n):
        if n in memo: return memo[n]
        label, ins = nodes[n], inputs.get(n, [])
        if label.startswith('#'): v = int(label[1:])
        elif label.startswith('Param '): v = args[int(label[6:])]
        elif label == '-' and len(ins) == 1: v = wrap64(-go(ins[0]))
        else:
            x, y = go(ins[0]), go(ins[1])
            if label == '+': v = wrap64(x + y)
            elif label == '-': v = wrap64(x - y)
            elif label == '*': v = wrap64(x * y)
            elif label == '/':
                if y == 0: raise ZeroDivisionError()
                v = wrap64(cdiv(x, y))
            else: raise ValueError(label)
        memo[n] = v
        return v
    return go(inputs[ret][1])

def parse_dot(text):
    funcs, cur = {}, None
    for line in text.splitlines():
        m = re.match(r'label="(\w+)";', line)
        if m:
            cur = funcs.setdefault(m.group(1), ({}, {}, []))
            continue
        m = re.match(r'(f\d+_\d+) \[.*label="([^"]*)"\]', line)
        if m:
            cur[0][m.group(1)] = m.group(2)
            if m.group(2) == 'Return': cur[2].append(m.group(1))
            continue
        m = re.match(r'(f\d+_\d+) -> (f\d+_\d+)', line)
        if m:
            cur[1].setdefault(m.group(1), []).append(m.group(2))
    return funcs

def main():
    total = int(sys.argv[1]) if len(sys.argv) > 1 else 200
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else random.randrange(2**32)
    rng = random.Random(seed)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    xcc = os.environ.get('XCC', os.path.join(root, 'xcc'))
    cc = os.environ.get('CC', 'cc')
    compared = skipped = 0

    with tempfile.TemporaryDirectory() as tmp:
        for batch in range(0, total, FUNCS_PER_FILE):
            funcs = []
            src = []
            for i in range(min(FUNCS_PER_FILE, total - batch)):
                g = Gen(rng)
                body = g.stmts(rng.randint(1, 8), 0)
                funcs.append((body, g.expr(3)))
                src.append('int f%d(int a, int b)\n{' % i)
                src += c_stmts(body, 1)
                src.append('\treturn %s;\n}\n' % c_expr(funcs[-1][1]))
            funcs_c = os.path.join(tmp, 'funcs.c')
            with open(funcs_c, 'w') as f:
                f.write('\n'.join(src))

            argsets = [[(rng.randint(-20, 20), rng.randint(-20, 20)) for _ in range(ARGS_PER_FUNC)] for _ in funcs]
            harness = ['#include <stdio.h>', '#include "funcs.c"', 'int main(void)', '{']
            for i, sets in enumerate(argsets):
                for a, b in sets:
                    try:
                        reference(funcs[i], a, b)
                    except UB:
                        continue
                    harness.append('\tprintf("%d %d %d %%d\\n", f%d(%d, %d));' % (i, a, b, i, a, b))
            harness.append('\treturn 0;\n}')
            harness_c = os.path.join(tmp, 'harness.c')
            with open(harness_c, 'w') as f:
                f.write('\n'.join(harness))

            exe = os.path.join(tmp, 'harness')
            subprocess.run([cc, '-w', '-O0', harness_c, '-o', exe], check=True)
            oracle = subprocess.run([exe], check=True, capture_output=True, text=True).stdout

            out = subprocess.run([xcc, funcs_c], capture_output=True, text=True)
            if out.returncode != 0:
                print('xcc failed (seed %d):\n%s' % (seed, out.stderr))
                return 1
            graphs = parse_dot(out.stdout)

            for line in oracle.splitlines():
                i, a, b, expect = map(int, line.split())
                nodes, inputs, rets = graphs['f%d' % i]
                try:
                    got = eval_graph(nodes, inputs, rets[0], [a, b])
                except ZeroDivisionError:
                    got = 'division by zero'
                compared += 1
                if got != expect:
                    print('MISMATCH (seed %d): f%d(%d, %d): gcc %s, xcc graph %s' % (seed, i, a, b, expect, got))
                    text = '\n'.join(src)
                    start = text.index('int f%d(int a, int b)\n' % i)
                    print(text[start:text.index('\n}\n', start) + 2])
                    return 1
            skipped += sum(len(s) for s in argsets) - len(oracle.splitlines())

    print('fuzz.py: %d functions, %d evaluations match gcc (%d UB samples skipped), seed %d'
          % (total, compared, skipped, seed))
    return 0

if __name__ == '__main__':
    sys.exit(main())
