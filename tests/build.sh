#!/bin/sh
# `xcc build` on the demo project: builds, the cache (what is recompiled
# after which change), options, steps. Works on a copy of tests/build/demo.
cd "$(dirname "$0")/.." || exit 1
XCC=${XCC:-$PWD/xcc}
case $XCC in /*) ;; *) XCC=$PWD/$XCC ;; esac
dir=$(mktemp -d "${TMPDIR:-/tmp}/xcc-build.XXXXXX") || exit 1
trap 'rm -rf "$dir"' EXIT
root=$PWD
cp -r tests/build/demo/build.c tests/build/demo/src "$dir"
cd "$dir" || exit 1
pass=0
fail=0

# check NAME EXPECTED-SUBSTRING COMMAND...: the output (stdout+stderr) contains it
check() {
	name=$1 want=$2
	shift 2
	out=$("$@" 2>&1)
	if printf '%s' "$out" | grep -qF -- "$want"; then
		pass=$((pass + 1))
	else
		fail=$((fail + 1))
		echo "FAIL: $name: expected '$want' in:"
		printf '%s\n' "$out" | sed 's/^/    /'
	fi
}

check "first build" "3 compiled, 0 cached, 2 linked" "$XCC" build
check "nothing changed" "0 compiled, 3 cached, 0 linked" "$XCC" build
check "run step" "hello world 49 5.0" "$XCC" build run
sleep 1; touch src/util.h
check "touched, unchanged" "0 compiled, 3 cached, 0 linked" "$XCC" build
printf '/* a comment */\n' >> src/util.h
check "header changed: its users" "3 compiled, 0 cached, 2 linked" "$XCC" build
printf '/* a comment */\n' >> src/util/norm.c
check "one source changed" "1 compiled, 2 cached, 2 linked" "$XCC" build
# whole project: main.c inlines util_square (another file): changing it recompiles both
printf '#include "util.h"\nint util_square(int x) { return x * x + 1; }\n' > src/util/square.c
check "an inlined function changed: its callers too" "2 compiled, 1 cached, 2 linked" "$XCC" build
check "the callers see it" "hello world 50 5.0" "$XCC" build run
printf '#include "util.h"\n/* only a comment */\nint util_square(int x) { return x * x + 1; }\n' > src/util/square.c
check "same graph: only its own file" "1 compiled, 2 cached, 2 linked" "$XCC" build
check "an option: the app's source" "1 compiled, 2 cached, 1 linked" "$XCC" build -Dgreeting=hi
check "the option's effect" "hi world 50 5.0" "$XCC" build run -Dgreeting=hi
check "a bool option" "hi, world! 50 5.0" "$XCC" build run -Dgreeting=hi -Dloud=true
check "back to the default: cached" "0 compiled, 3 cached, 1 linked" "$XCC" build
check "help lists the steps" "build and run the app" "$XCC" build --help
check "help lists the options" "-Dgreeting" "$XCC" build --help
check "unknown step" "no step 'nope'" "$XCC" build nope
check "unknown option" "unknown option '-Dtypo'" "$XCC" build -Dtypo=1
printf 'int broken(void) { return x; }\n' > src/util/broken.c
check "a compile error" "use of undeclared identifier 'x'" "$XCC" build
check "the build stops" "1 file failed to compile" "$XCC" build
rm src/util/broken.c
check "single job" "0 compiled, 3 cached, 0 linked" "$XCC" build -j 1
check "clean" "3 compiled, 0 cached, 2 linked" sh -c "\"$XCC\" build --clean && \"$XCC\" build"

# a program for no operating system: xcc_kernel, assembly, a linker script, a command step
mkdir "$dir/bare"
cp -r "$root/tests/build/bare/build.c" "$root/tests/build/bare/link.ld" "$root/tests/build/bare/src" "$dir/bare"
cd "$dir/bare" || exit 1
check "bare: first build" "2 compiled, 0 cached, 1 linked" "$XCC" build
check "bare: it runs" "bare 1240" "$XCC" build run
check "bare: a command step" "command ran" "$XCC" build run
check "bare: no interpreter, no C library" "0" sh -c 'readelf -l xcc-out/bin/kernel | grep -c INTERP; nm xcc-out/bin/kernel | grep -c " U "'
printf '/* moved */\n' >> link.ld
check "bare: linker script changed: relinked" "0 compiled, 2 cached, 1 linked" "$XCC" build
printf '/* comment */\n' >> src/sysno.h
check "bare: a header of the assembly changed" "1 compiled, 1 cached, 1 linked" "$XCC" build
printf 'double half(double x) { return x / 2; }\n' > src/fp.c
check "bare: no floating point" "'half' uses floating point, which -mgeneral-regs-only forbids" "$XCC" build
rm src/fp.c

# library code built only as used: a package (modules) and a static library
mkdir "$dir/pkg"
cp -r "$root/tests/build/pkg/build.c" "$root/tests/build/pkg/deps" "$root/tests/build/pkg/lib" "$root/tests/build/pkg/mods" "$root/tests/build/pkg/src" "$dir/pkg"
cd "$dir/pkg" || exit 1
check "pkg: first build" "5 compiled, 0 cached, 2 linked" "$XCC" build
check "pkg: it runs" "gcd 6 lcm 12 small 42" "$XCC" build run
check "pkg: an imported module, from the include path" "tool 42" "$XCC" build run
check "pkg: only what is used" "0" sh -c 'nm xcc-out/bin/app | grep -cE "report|primes|banner|helper|big|unused_one|thrice"'
sed 's|	return 0;|	ops::report();\n	return 0;|' src/main.xc > src/main.tmp && mv src/main.tmp src/main.xc
check "pkg: a new use rebuilds the package" "2 compiled, 3 cached, 1 linked" "$XCC" build
check "pkg: with what it needs" "mathx report" "$XCC" build run
check "pkg: its data (its helper is inlined)" "3" sh -c 'nm xcc-out/bin/app | grep -cE "report|primes|banner|helper"'
sed '/ops::report/d' src/main.xc > src/main.tmp && mv src/main.tmp src/main.xc
check "pkg: back: all cached" "0 compiled, 5 cached, 1 linked" "$XCC" build
check "pkg: an installed library is whole" "unused_one" sh -c '"$0" build -Dinstall-lib=true && nm xcc-out/lib/libsmall.a' "$XCC"

echo "build.sh: $pass passed, $fail failed"
[ $fail -eq 0 ]
