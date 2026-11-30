#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
src=$root/tests/riscv
xcc=${XCC:-$root/xcc}
qemu=${QEMU_SYSTEM_RISCV64:-qemu-system-riscv64}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$xcc" --target=riscv64-elf -march=rva23s64 -mgeneral-regs-only \
	-T "$src/kernel.ld" "$src/kernel_start.S" "$src/kernel.c" -o "$tmp/kernel"
timeout 30 "$qemu" -machine virt -smp 2 -bios none -nographic -kernel "$tmp/kernel"
echo 'riscv: bare kernel CSR, interrupt, fence, two-hart atomic and trap-return checks passed'
