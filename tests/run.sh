#!/bin/sh
# End-to-end tests: compile each tests/cases/*.c with ./xcc and compare
# stdout + stderr (colors stripped) + exit status with the .expected file.
# A first line `// xcc-flags: ...` passes options to xcc.
#
#   tests/run.sh            run all cases
#   tests/run.sh --update   regenerate .expected files (review the diff!)

cd "$(dirname "$0")/.." || exit 1
XCC=${XCC:-./xcc}
update=0
[ "$1" = "--update" ] && update=1

pass=0
fail=0
for src in tests/cases/*.c; do
	expected="${src%.c}.expected"
	# Optional options on the first line: // xcc-flags: -Wall -Wextra
	flags=$(sed -n '1s|^// xcc-flags: *||p' "$src")
	actual=$("$XCC" $flags "$src" 2>&1; echo "exit: $?")
	actual=$(printf '%s\n' "$actual" | sed 's/\x1b\[[0-9;]*m//g')

	if [ $update -eq 1 ]; then
		printf '%s\n' "$actual" > "$expected"
		continue
	fi

	if [ -f "$expected" ] && [ "$actual" = "$(cat "$expected")" ]; then
		pass=$((pass + 1))
	else
		fail=$((fail + 1))
		echo "FAIL: $src"
		printf '%s\n' "$actual" | diff -u "$expected" - | sed 's/^/    /'
	fi
done

[ $update -eq 1 ] && { echo "updated expected output"; exit 0; }
echo "run.sh: $pass passed, $fail failed"
[ $fail -eq 0 ]
