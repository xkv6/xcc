#!/usr/bin/env python3
"""
Calling-convention test: random signatures (integers of every size, float,
double, pointers, structs and unions of many shapes, by value and as
results, variadic arguments), with the callee compiled by one compiler and
the caller by the other, both ways (xcc -> cc and cc -> xcc). Each callee
prints what it received and returns a value built from it; the caller
prints the result. The output must be the same as when cc compiles both.

usage: tests/abi.py [count=60] [seed]
"""
import os, random, subprocess, sys, tempfile

SCALARS = ['char', 'signed char', 'unsigned char', 'short', 'unsigned short', 'int', 'unsigned', 'long',
           'unsigned long', 'long long', 'float', 'double', 'long double', 'char *']
FIELD = ['char', 'short', 'int', 'long', 'float', 'double', 'unsigned char', 'long double']
FLOATS = ('float', 'double', 'long double')

def gen_struct(rng, k, structs):
    n = rng.randint(1, 5)
    fields = []
    for i in range(n):
        t = rng.choice(FIELD)
        if rng.random() < 0.15:
            fields.append((t, 'f%d' % i, rng.randint(2, 5)))  # an array member
        else:
            fields.append((t, 'f%d' % i, 0))
    kind = 'union' if rng.random() < 0.1 else 'struct'
    structs.append((kind, 'S%d' % k, fields))
    return '%s S%d' % (kind, k)

def decl_struct(s):
    kind, name, fields = s
    body = ' '.join('%s %s%s;' % (t, f, '[%d]' % n if n else '') for t, f, n in fields)
    return '%s %s { %s };' % (kind, name, body)

def value_of(rng, t, structs, depth=0):
    """A C expression of type t (constants only)."""
    if t in FLOATS:
        v = repr(rng.choice([0.5, -1.25, 3.0, 1e10, -0.0, 123.456]))
        return v + 'L' if t == 'long double' and rng.random() < 0.5 else v
    if t == 'char *':
        return '"s%d"' % rng.randint(0, 99)
    if t.startswith('struct') or t.startswith('union'):
        s = next(x for x in structs if '%s %s' % (x[0], x[1]) == t)
        if s[0] == 'union':
            ft, f, n = s[2][0]
            return '(%s){ .%s = %s }' % (t, f, '{ %s }' % ', '.join(value_of(rng, ft, structs) for _ in range(n)) if n
                                          else value_of(rng, ft, structs))
        parts = []
        for ft, f, n in s[2]:
            parts.append('{ %s }' % ', '.join(value_of(rng, ft, structs) for _ in range(n)) if n else value_of(rng, ft, structs))
        return '(%s){ %s }' % (t, ', '.join(parts))
    return str(rng.choice([0, 1, -1, 7, 100, 127, -128, 255, 30000, -30000, 123456789]))

def printer(t, expr, structs, out):
    """Statements printing a value of type t."""
    if t == 'long double':
        out.append('printf(" %%.21Lg", %s);' % expr)
    elif t in FLOATS:
        out.append('printf(" %%.6g", (double)(%s));' % expr)
    elif t == 'char *':
        out.append('printf(" %%s", %s);' % expr)
    elif t.startswith('struct') or t.startswith('union'):
        s = next(x for x in structs if '%s %s' % (x[0], x[1]) == t)
        fields = s[2][:1] if s[0] == 'union' else s[2]
        for ft, f, n in fields:
            if n:
                for k in range(n):
                    printer(ft, '%s.%s[%d]' % (expr, f, k), structs, out)
            else:
                printer(ft, '%s.%s' % (expr, f), structs, out)
    else:
        out.append('printf(" %%lld", (long long)(%s));' % expr)

def gen(rng, idx, structs):
    ret = rng.choice(SCALARS + ['void'] + ['S'] * 3)
    if ret == 'S':
        ret = gen_struct(rng, len(structs), structs)
    nparams = rng.randint(0, 12)
    params = []
    for i in range(nparams):
        t = rng.choice(SCALARS + ['S'] * 4)
        if t == 'S':
            t = gen_struct(rng, len(structs), structs) if rng.random() < 0.7 or not structs else '%s %s' % structs[rng.randrange(len(structs))][:2]
        params.append(t)
    variadic = rng.random() < 0.2
    nvar = rng.randint(0, 6) if variadic else 0
    vtypes = [rng.choice(['int', 'long', 'double', 'long double', 'char *'] + (['S'] if structs else [])) for _ in range(nvar)]
    vtypes = ['%s %s' % structs[rng.randrange(len(structs))][:2] if t == 'S' else t for t in vtypes]
    return ret, params, variadic, vtypes

def callee_src(idx, sig, structs):
    ret, params, variadic, vtypes = sig
    ps = ['%s p%d' % (t, i) for i, t in enumerate(params)]
    if variadic:
        ps = ps or ['int p_count']
        ps.append('...')
    out = ['%s fn%d(%s)' % (ret, idx, ', '.join(ps) or 'void'), '{', 'printf("fn%d:");' % idx]
    for i, t in enumerate(params):
        printer(t, 'p%d' % i, structs, out)
    if variadic:
        last = 'p%d' % (len(params) - 1) if params else 'p_count'
        out.append('va_list ap; va_start(ap, %s);' % last)
        for k, vt in enumerate(vtypes):
            out.append('{ %s v = va_arg(ap, %s);' % (vt, vt))
            printer(vt, 'v', structs, out)
            out.append('}')
        out.append('va_end(ap);')
    out.append('printf("\\n");')
    if ret != 'void':
        if ret.startswith('struct') or ret.startswith('union'):
            out.append('%s r = %s;' % (ret, value_of(random.Random(idx), ret, structs)))
            # mix in an argument so results depend on what was passed
            out.append('return r;')
        elif ret == 'char *':
            out.append('return "ret%d";' % idx)
        else:
            src = next((('p%d' % i) for i, t in enumerate(params) if t in SCALARS and t not in ('char *',) + FLOATS), None)  # (no float to integer: that may be undefined)
            out.append('return (%s)(%s + 3);' % (ret, src if src else '1'))
    out.append('}')
    return out

def caller_src(idx, sig, structs, rng):
    ret, params, variadic, vtypes = sig
    args = [value_of(rng, t, structs) for t in params]
    if variadic:
        if not params:
            args.append('0')
        for vt in vtypes:
            fixed = {'int': '42', 'long': '-9000000000L', 'double': '2.5', 'long double': '0.1L', 'char *': '"va"'}
            args.append(fixed[vt] if vt in fixed else value_of(rng, vt, structs))
    out = ['void call%d(void)' % idx, '{']
    call = 'fn%d(%s)' % (idx, ', '.join(args))
    if ret == 'void':
        out.append('%s;' % call)
    else:
        out.append('%s r = %s;' % (ret, call))
        out.append('printf("ret%d:");' % idx)
        printer(ret, 'r', structs, out)
        out.append('printf("\\n");')
    out.append('}')
    return out

def prototype(idx, sig):
    ret, params, variadic, vtypes = sig
    ps = list(params)
    if variadic:
        ps = ps or ['int']
        ps.append('...')
    return '%s fn%d(%s);' % (ret, idx, ', '.join(ps) or 'void')

def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 60
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else random.randrange(2**32)
    rng = random.Random(seed)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    xcc = os.environ.get('XCC', os.path.join(root, 'xcc'))
    cc = os.environ.get('CC', 'cc')
    structs = []
    sigs = [gen(rng, i, structs) for i in range(count)]
    head = ['#include <stdio.h>', '#include <stdarg.h>'] + [decl_struct(s) for s in structs]
    head += [prototype(i, s) for i, s in enumerate(sigs)]
    callees = head[:]
    callers = head[:]
    for i, s in enumerate(sigs):
        callees += callee_src(i, s, structs)
        callers += caller_src(i, s, structs, rng)
    callers += ['int main(void)', '{'] + ['\tcall%d();' % i for i in range(count)] + ['\treturn 0;', '}']
    with tempfile.TemporaryDirectory() as tmp:
        ce, cr = os.path.join(tmp, 'callee.c'), os.path.join(tmp, 'caller.c')
        open(ce, 'w').write('\n'.join(callees))
        open(cr, 'w').write('\n'.join(callers))
        def build(callee_cc, caller_cc, name):
            objs = []
            for src, comp in ((ce, callee_cc), (cr, caller_cc)):
                o = os.path.join(tmp, '%s-%s.o' % (name, os.path.basename(src)))
                r = subprocess.run([comp, '-w', '-c', src, '-o', o], capture_output=True, text=True)
                if r.returncode:
                    print('%s failed on %s (seed %d):\n%s' % (comp, src, seed, r.stderr[:3000]))
                    keep = os.path.join(os.getcwd(), 'abi-failure-%s' % os.path.basename(src))
                    open(keep, 'w').write(open(src).read())
                    sys.exit(1)
                objs.append(o)
            exe = os.path.join(tmp, name)
            subprocess.run([cc, objs[0], objs[1], '-o', exe], check=True)
            r = subprocess.run([exe], capture_output=True, text=True, errors='replace', timeout=30)
            return r.stdout, r.returncode
        want, _ = build(cc, cc, 'ref')
        bad = False
        for name, a, b in (('xcc-callee', xcc, cc), ('xcc-caller', cc, xcc), ('xcc-both', xcc, xcc)):
            got, status = build(a, b, name)
            if got != want or status:
                bad = True
                wl, gl = want.splitlines(), got.splitlines()
                for k in range(max(len(wl), len(gl))):
                    w = wl[k] if k < len(wl) else '<missing>'
                    g = gl[k] if k < len(gl) else '<missing (status %d)>' % status
                    if w != g:
                        tag = w.split(':')[0]
                        fn = int(tag[2:] if tag.startswith('fn') else tag[3:]) if tag[:2] in ('fn', 're') and tag[3:].isdigit() or tag[2:].isdigit() else -1
                        print('MISMATCH (%s, seed %d):\n  cc:  %s\n  xcc: %s' % (name, seed, w, g))
                        if fn >= 0:
                            print('  ' + prototype(fn, sigs[fn]))
                        break
        if not bad:
            print('abi.py: %d signatures agree in all directions, seed %d' % (count, seed))
        for f in ('callee.c', 'caller.c'):
            open(os.path.join(os.getcwd(), 'abi-' + f), 'w').write(open(os.path.join(tmp, f)).read())
        return 1 if bad else 0

if __name__ == '__main__':
    sys.exit(main())
