.text
.globl enter_interrupt
enter_interrupt:
	# Construct the long-mode interrupt frame and enter without a call.
	mov %rsp, %r10
	xor %eax, %eax
	mov %ss, %ax
	push %rax
	push %r10
	pushfq
	mov %cs, %ax
	push %rax
	lea 1f(%rip), %rax
	push %rax
	test %rsi, %rsi
	jz 2f
	push %rsi
2:	jmp *%rdi
1:	ret
.section .note.GNU-stack,"",@progbits
