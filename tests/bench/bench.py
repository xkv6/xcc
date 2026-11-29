#!/usr/bin/env python3
"""
Benchmarks of the generated code (and of the compiler).

For each tests/bench/*.c: compiled by xcc, gcc -O0 and gcc -O2; the
outputs must agree; run time (best of --runs), .text size, compile time.
Then "self": xcc compiled by xcc, timed compiling parser.c (against the
gcc -O2 build of the same compiler), and the compiler's own compile time
and peak memory on parser.c.

usage: tests/bench/bench.py [--runs N] [--save FILE] [--compare FILE] [names...]
       (XCC_FLAGS: options for xcc, e.g. -march=native)
Saved results (JSON) let a later run print the change per benchmark.
"""
import json, os, re, resource, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
XCC = os.environ.get('XCC', os.path.join(ROOT, 'xcc'))
CC = os.environ.get('CC', 'gcc')
XFLAGS = os.environ.get('XCC_FLAGS', '').split()   # e.g. XCC_FLAGS=-march=native
def makefile_sources():
    # xcc's own sources, as the Makefile lists them (SRC:=a.c\ b.c\ ...)
    text = open(os.path.join(ROOT, 'Makefile')).read()
    m = re.search(r'^SRC:=((?:.*\\\n)*.*)$', text, re.M)
    return [w[:-2] for w in re.findall(r'[\w/]+\.c', m.group(1))]


SRCS = makefile_sources()
DEFS = ['-DXCC_INCLUDE_DIR="%s/include"' % ROOT, '-DXCC_LIB_DIR="%s/lib"' % ROOT]


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        sys.exit('failed: %s\n%s%s' % (' '.join(cmd), r.stdout[-2000:], r.stderr[-2000:]))
    return r


def timed(cmd, runs):
    """Best wall time of `runs` runs, its output, and the peak RSS (KB) of the children."""
    best, out = None, None
    for _ in range(runs):
        t = time.perf_counter()
        r = run(cmd)
        dt = time.perf_counter() - t
        best = dt if best is None or dt < best else best
        out = r.stdout
    return best, out


def peak_kb(cmd):
    pid = os.fork()
    if pid == 0:
        devnull = os.open(os.devnull, os.O_WRONLY)
        os.dup2(devnull, 1)
        os.dup2(devnull, 2)
        os.execvp(cmd[0], cmd)
    _, status, ru = os.wait4(pid, 0)
    return ru.ru_maxrss


def text_size(path):
    lines = run(['size', path]).stdout.splitlines()
    return int(lines[1].split()[0])


def main():
    args = sys.argv[1:]
    runs, save, compare, names = 3, None, None, []
    while args:
        a = args.pop(0)
        if a == '--runs':
            runs = int(args.pop(0))
        elif a == '--save':
            save = args.pop(0)
        elif a == '--compare':
            compare = args.pop(0)
        else:
            names.append(a)
    base = json.load(open(compare)) if compare else {}
    results = {}
    benches = sorted(f[:-2] for f in os.listdir(HERE) if f.endswith('.c'))
    if names:
        benches = [b for b in benches if b in names]

    def show(name, key, value, fmt, lower_better=True):
        old = base.get(name, {}).get(key)
        delta = ''
        if old:
            delta = ' (%+.1f%%)' % (100.0 * (value - old) / old)
        return fmt % value + delta

    with tempfile.TemporaryDirectory() as tmp:
        print('%-8s %24s %10s %10s %20s %10s' % ('', 'xcc run', 'gcc -O0', 'gcc -O2', 'xcc text', 'gcc -O2'))
        ratios = []
        for b in benches:
            src = os.path.join(HERE, b + '.c')
            r = {}
            exes = {}
            for name, cmd in (('xcc', [XCC] + XFLAGS), ('O0', [CC, '-O0']), ('O2', [CC, '-O2'])):
                obj, exe = os.path.join(tmp, b + name + '.o'), os.path.join(tmp, b + name)
                t = time.perf_counter()
                run(cmd + ['-w', '-c', src, '-o', obj])
                r['compile_' + name] = time.perf_counter() - t
                run([CC, obj, '-o', exe, '-lm'])
                r['text_' + name] = text_size(obj)
                exes[name] = exe
            outs = {}
            for name in ('xcc', 'O0', 'O2'):
                r['run_' + name], outs[name] = timed([exes[name]], runs)
            if not (outs['xcc'] == outs['O0'] == outs['O2']):
                sys.exit('%s: outputs differ:\n xcc: %s gcc -O0: %s gcc -O2: %s' % (b, outs['xcc'], outs['O0'], outs['O2']))
            results[b] = r
            ratios.append(r['run_xcc'] / r['run_O2'])
            print('%-8s %24s %9.3fs %9.3fs %20s %10d' % (b, show(b, 'run_xcc', r['run_xcc'], '%.3fs'), r['run_O0'], r['run_O2'],
                                                     show(b, 'text_xcc', r['text_xcc'], '%d'), r['text_O2']))

        # The compiler as a benchmark: built by xcc, compiling parser.c.
        if not names or 'self' in names:
            sd = os.path.join(tmp, 'self')
            os.mkdir(sd)
            text = 0
            for f in SRCS:
                o = os.path.join(sd, f + '.o')
                run([XCC, '-w', '-c'] + DEFS + [os.path.join(ROOT, f + '.c'), '-o', o])
                text += text_size(o)
            selfx = os.path.join(sd, 'xcc')
            run([CC] + [os.path.join(sd, f + '.o') for f in SRCS] + ['-o', selfx])
            job = ['-w', '-c'] + DEFS + [os.path.join(ROOT, 'parser.c'), '-o', os.path.join(tmp, 'p.o')]
            r = {}
            r['run_xcc'], _ = timed([selfx] + job, runs)
            r['run_O2'], _ = timed([XCC] + job, runs)
            r['text_xcc'] = text
            r['compile_parser'] = r['run_O2']
            r['peak_kb'] = peak_kb([XCC] + job)
            results['self'] = r
            ratios.append(r['run_xcc'] / r['run_O2'])
            print('%-8s %24s %10s %9.3fs %20s' % ('self', show('self', 'run_xcc', r['run_xcc'], '%.3fs'), '', r['run_O2'],
                                                show('self', 'text_xcc', r['text_xcc'], '%d')))
            print('compiler (gcc -O2 build) on parser.c: %s, peak %s KB' % (
                show('self', 'compile_parser', r['compile_parser'], '%.3fs'), show('self', 'peak_kb', r['peak_kb'], '%d')))

        g = 1.0
        for x in ratios:
            g *= x
        g **= 1.0 / len(ratios)
        print('geometric mean of run time, xcc / gcc -O2: %.2f' % g)
        results['geomean'] = g
    if save:
        json.dump(results, open(save, 'w'), indent=1)


if __name__ == '__main__':
    main()
