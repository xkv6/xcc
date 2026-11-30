#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
xcc=${XCC:-$root/xcc}
dwarfdump=${LLVM_DWARFDUMP:-llvm-dwarfdump}
readelf=${READELF:-readelf}
qemu=${QEMU_RISCV64:-qemu-riscv64}
src=$root/tests/toolchain
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/place.ld" <<'EOF'
SECTIONS { .xcc_init : { KEEP(*(.kernel.text)) } }
INSERT AFTER .text;
EOF

for target in x86_64-linux riscv64-linux; do
	"$xcc" --target="$target" -g -c "$src/debug.c" -o "$tmp/debug.o"
	"$xcc" --target="$target" -g -c "$src/main.c" -o "$tmp/main.o"
	"$readelf" -SW "$tmp/debug.o" >"$tmp/sections"
	grep -E '\.kernel\.text +PROGBITS .* AX ' "$tmp/sections" >/dev/null
	grep -E '\.kernel\.data +PROGBITS .* WA ' "$tmp/sections" >/dev/null
	grep -E '\.kernel\.rodata +PROGBITS .* A ' "$tmp/sections" >/dev/null
	grep -E '\.bss\.kernel +NOBITS .* WA .* 32$' "$tmp/sections" >/dev/null
	grep -E '\.tbss\.kernel +NOBITS .* WAT ' "$tmp/sections" >/dev/null
	"$dwarfdump" --verify "$tmp/debug.o"
	if [ "$target" = riscv64-linux ]; then
		"$xcc" --target="$target" -T "$tmp/place.ld" "$root/tests/riscv/start.S" "$tmp/main.o" "$tmp/debug.o" -o "$tmp/prog"
		"$qemu" "$tmp/prog"
	else
		"$xcc" -T "$tmp/place.ld" "$tmp/main.o" "$tmp/debug.o" -o "$tmp/prog"
		"$tmp/prog"
	fi
	"$readelf" -SW "$tmp/prog" >"$tmp/sections"
	grep -q '\.xcc_init ' "$tmp/sections"
	"$dwarfdump" --verify "$tmp/prog"
	"$dwarfdump" --debug-info "$tmp/prog" >"$tmp/info"
	grep -q 'DW_TAG_formal_parameter' "$tmp/info"
	grep -q 'DW_OP_fbreg' "$tmp/info"
	grep -q 'DW_AT_name.*"copy"' "$tmp/info"
	grep -q 'DW_AT_name.*"pair"' "$tmp/info"
	grep -q 'DW_AT_name.*"state"' "$tmp/info"
	grep -q 'DW_OP_form_tls_address' "$tmp/info"
	grep -q 'DW_AT_name.*"main"' "$tmp/info"
	"$dwarfdump" --debug-frame "$tmp/prog" >"$tmp/frame"
	grep -q ' FDE ' "$tmp/frame"
	grep -q 'DW_CFA_def_cfa' "$tmp/frame"
	if grep -q 'DW_AT_name.*"unused"' "$tmp/info"; then
		echo 'unexpected debug entry for a discarded function' >&2
		exit 1
	fi
	"$readelf" --debug-dump=decodedline "$tmp/prog" >"$tmp/lines"
	grep -Eq 'debug\.c +15 ' "$tmp/lines"
	grep -Eq 'main\.c +2 ' "$tmp/lines"
done

"$xcc" -g -g0 -c "$src/main.c" -o "$tmp/no-debug.o"
"$readelf" -SW "$tmp/no-debug.o" >"$tmp/sections"
if grep -q '\.debug_' "$tmp/sections"; then
	echo 'unexpected debug information with -g0' >&2
	exit 1
fi
printf '%s\n' 'void f(void) { __asm__("invalid_instruction"); }' >"$tmp/invalid.c"
if "$xcc" -c "$tmp/invalid.c" -o "$tmp/invalid.o" 2>"$tmp/diagnostic"; then
	echo 'invalid inline assembly produced an object' >&2
	exit 1
fi
grep -q 'invalid.c:1:.*error: Clang rejected the inline assembly' "$tmp/diagnostic"

mkdir "$tmp/project"
cat >"$tmp/project/build.c" <<'EOF'
#include <xcc/build.h>
void build(struct xcc_build *b)
{
	struct xcc_artifact *lib = xcc_static_library(b, "asmdata");
	xcc_source(lib, "lib.c");
	struct xcc_artifact *exe = xcc_executable(b, "asmtest");
	xcc_source(exe, "main.c");
	xcc_flag(exe, "-Werror");
	xcc_link_artifact(exe, lib);
	xcc_install(exe);
}
EOF
cat >"$tmp/project/lib.c" <<'EOF'
int asm_data __attribute__((section(".kernel.data"))) = 17;
EOF
cat >"$tmp/project/main.c" <<'EOF'
int main(void)
{
	int value;
	__asm__ ("movl asm_data(%%rip), %0" : "=r" (value));
	return value != 17;
}
EOF
(cd "$tmp/project" && "$xcc" build && xcc-out/bin/asmtest)
echo 'toolchain: custom ELF sections and linked DWARF passed on both targets'
