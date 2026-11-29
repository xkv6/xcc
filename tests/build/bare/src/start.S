#include "sysno.h"
	.text
	.globl _start
_start:
	xor %ebp, %ebp
	and $-16, %rsp
	call kmain
	mov %eax, %edi
	mov $SYS_EXIT, %eax
	syscall

	/* long sys_write(int fd, const void *buf, unsigned long n) */
	.globl sys_write
sys_write:
	mov $SYS_WRITE, %eax
	syscall
	ret
	.section .note.GNU-stack, "", @progbits
