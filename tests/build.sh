#!/bin/sh
# `xcc build` on the demo project: builds, the cache (what is recompiled
# after which change), options, steps. Works on a copy of tests/build/demo.
cd "$(dirname "$0")/.." || exit 1
XCC=${XCC:-$PWD/xcc}
case $XCC in /*) ;; *) XCC=$PWD/$XCC ;; esac
dir=$(mktemp -d "${TMPDIR:-/tmp}/xcc-build.XXXXXX") || exit 1
trap 'rm -rf "$dir"' EXIT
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

echo "build.sh: $pass passed, $fail failed"
[ $fail -eq 0 ]
