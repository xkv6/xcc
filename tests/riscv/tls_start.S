.text
.globl _start
_start:
	call main
	li a7, 93
	ecall

.globl set_tp
set_tp:
	mv tp, a0
	ret
