.section .text.boot,"ax"
.globl _start
_start:
	csrr t0, mhartid
	bnez t0, secondary
	la sp, stack_top
	call kernel_main
	li t0, 0x100000
	sw a0, 0(t0)
1:	wfi
	j 1b

secondary:
	la sp, secondary_stack_top
	call kernel_secondary
	j 1b

.globl raise_trap
raise_trap:
	li a0, 41
	li t0, 123
	ecall
	add a0, a0, t0
	ret

.globl raise_supervisor_trap
raise_supervisor_trap:
	li t0, -1
	csrw pmpaddr0, t0
	li t0, 0x1f
	csrw pmpcfg0, t0
	li t0, 1 << 9
	csrs medeleg, t0
	li t0, 3 << 11
	csrc mstatus, t0
	li t0, 1 << 11
	csrs mstatus, t0
	la t0, 3f
	csrw mepc, t0
	mret
3:	li a0, 41
	li t0, 123
	ecall
	add a0, a0, t0
	ret

.section .bss,"aw",@nobits
.balign 16
	.skip 4096
stack_top:
	.skip 4096
secondary_stack_top:
