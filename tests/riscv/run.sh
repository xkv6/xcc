#!/bin/sh
# Cross-assemble the initialization, exercise the ISA paths, and mix LP64 objects.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
src=$root/tests/riscv
xcc=${XCC:-$root/xcc}
qemu=${QEMU_RISCV64:-qemu-riscv64}
clang=${CLANG:-clang}
objdump=${LLVM_OBJDUMP:-llvm-objdump}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
run_case() {
	cpu=$1
	arch=$2
	shift 2
	"$xcc" --target=riscv64-linux -march="$arch" -fno-inline "$@" \
		"$src/start.S" "$src/core.c" -o "$tmp/$arch"
	"$qemu" -cpu "$cpu" "$tmp/$arch"
}

run_case rv64i rv64i
run_case rv64,v=false,zbb=false rv64im
run_case rva22u64 rva22u64
run_case rva23u64 rva23u64 -DEXPECT_V
run_case rva23u64 rva22u64_v -DEXPECT_V
for len in 128 256 512; do
	"$qemu" -cpu "rv64,v=true,vlen=$len,vext_spec=v1.0" "$tmp/rva23u64"
done
"$objdump" -d --mattr=+v,+zba,+zbb "$tmp/rva23u64" > "$tmp/profile.dis"
grep -q 'vsetvli' "$tmp/profile.dis"
grep -q 'vle8.v' "$tmp/profile.dis"
grep -q 'vse8.v' "$tmp/profile.dis"
grep -q 'vmv.v.i' "$tmp/profile.dis"
grep -q 'cpop' "$tmp/profile.dis"
grep -q 'sh3add' "$tmp/profile.dis"
"$objdump" -d --mattr=+v,+zba,+zbb "$tmp/rv64im" > "$tmp/scalar.dis"
if grep -E 'vsetvli|cpop|rev8|sh[123]add' "$tmp/scalar.dis"; then
	echo "unexpected extension in RV64IM executable" >&2
	exit 1
fi

run_case rv64,v=false rva23s64 -mgeneral-regs-only
"$objdump" -d --mattr=+v "$tmp/rva23s64" > "$tmp/kernel.dis"
if grep -q 'vsetvli' "$tmp/kernel.dis"; then
	echo "unexpected vector instruction with -mgeneral-regs-only" >&2
	exit 1
fi

"$xcc" --target=riscv64-elf -march=rv64imv_zbb -c "$src/core.c" -o "$tmp/explicit.o"
if "$xcc" --target=riscv64-elf -march=rv64im_unsupported -c "$src/core.c" -o "$tmp/bad.o" 2>"$tmp/diag"; then
	echo "accepted an unsupported extension" >&2
	exit 1
fi

for unit in abi_callee abi_caller; do
	"$xcc" --target=riscv64-elf -march=rv64imfd -c "$src/$unit.c" -o "$tmp/$unit-xcc.o"
	"$clang" --target=riscv64-none-elf -march=rv64imfd -mabi=lp64 -ffreestanding \
		-c "$src/$unit.c" -o "$tmp/$unit-clang.o"
done
for pair in 'xcc clang' 'clang xcc' 'xcc xcc'; do
	set -- $pair
	"$xcc" --target=riscv64-linux -march=rv64imfd "$src/start.S" \
		"$tmp/abi_callee-$1.o" "$tmp/abi_caller-$2.o" -o "$tmp/abi"
	"$qemu" "$tmp/abi"
done
mkdir -p "$tmp/project/src"
cp "$src/core.c" "$src/start.S" "$tmp/project/src/"
cat >"$tmp/project/build.c" <<'BUILD'
#include <xcc/build.h>

void build(struct xcc_build *b)
{
	struct xcc_artifact *k = xcc_kernel(b, "kernel");
	xcc_target(k, "riscv64-elf");
	xcc_flag(k, "-march=rva23s64");
	xcc_sources(k, "src");
	xcc_install(k);
}
BUILD
(cd "$tmp/project" && "$xcc" build && "$qemu" -cpu rv64,v=false xcc-out/bin/kernel)
for test in run_atomics run_kernel_barrier run_inline_asm; do
	"$xcc" --target=riscv64-linux -march=rva23u64 -mgeneral-regs-only "$src/start.S" 		"$root/tests/cases/$test.c" -o "$tmp/$test"
	"$qemu" -cpu rva23u64 "$tmp/$test"
done
if "$xcc" --target=riscv64-elf -march=rv64i -c "$root/tests/cases/run_atomics.c" 	-o "$tmp/no-atomic.o" 2>"$tmp/no-atomic.err"; then
	echo "accepted atomic RMW without the A extension" >&2
	exit 1
fi
grep -q 'atomic read-modify-write requires the A extension' "$tmp/no-atomic.err"
"$xcc" --target=riscv64-linux -T "$src/tls.ld" "$src/tls_start.S" "$src/tls.c" -o "$tmp/tls"
"$qemu" "$tmp/tls"
echo 'riscv: scalar, Zbb, RVV and mixed LP64 ABI checks passed'
