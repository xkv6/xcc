#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
xcc=${XCC:-$root/xcc}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$xcc" --target=x86_64-elf -mno-red-zone -mgeneral-regs-only -c \
	"$root/tests/kernel/atomic_worker.c" -o "$tmp/worker.o"
"${CC:-cc}" -pthread "$root/tests/kernel/thread_driver.c" "$tmp/worker.o" -o "$tmp/threads"
timeout 30 "$tmp/threads"
"$xcc" --target=x86_64-elf -mno-red-zone -mgeneral-regs-only -c 	"$root/tests/kernel/interrupt.c" -o "$tmp/interrupt.o"
"${CC:-cc}" "$root/tests/kernel/interrupt.S" "$tmp/interrupt.o" -o "$tmp/interrupt"
"$tmp/interrupt"
printf '%s\n' 'kernel: concurrent atomic updates and acquire/release locking and interrupt entry passed'
