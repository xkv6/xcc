// xcc-flags: -fno-inline
// xcc-run
static int in_asm __attribute__((section(".kernel.data"))) = 7;
static int result __attribute__((section(".bss.kernel")));

static int entry(int arg) __attribute__((section(".kernel.text")));
static int entry(int arg)
{
	int value;
	unsigned wide;
	unsigned char narrow = 254;
#if defined(__riscv)
	__asm__ volatile ("add %[out], %[out], %[arg]\n\tlla t0, %[src]\n\tlw s1, 0(t0)\n\tadd %[out], %[out], s1"
			  : [out] "= &r" (value) : "[out]" (5), [arg] "r" (arg), [src] "i" (&in_asm) : "t0", "s1", "memory");
	__asm__ ("li %0, 0xffffffff" : "=r" (wide));
	__asm__ ("addi %0, %0, %1" : "+r" (narrow) : "i" (3));
	__asm__ ("sw %1, %0" : "=m" (result) : "r" (value));
#else
	__asm__ volatile ("addl %[arg], %[out]\n\tmovl %c[src](%%rip), %%ebx\n\taddl %%ebx, %[out]"
			  : [out] "=&r" (value) : "[out]" (5), [arg] "r" (arg), [src] "i" (&in_asm) : "ebx", "cc", "memory");
	__asm__ ("movl $%c1, %0" : "=a" (wide) : "i" (-1));
	__asm__ ("addb %1, %0" : "+q" (narrow) : "i" (3) : "cc");
	__asm__ ("movl %1, %0" : "=m" (result) : "r" (value));
#endif
	asm volatile (".Lxcc_test%=:" ::: "memory");
	return wide != 0xffffffffu || narrow != 1 || result != 42;
}

static int asm(const char *s) { return *s != 'x'; }

static int reg_only(unsigned char byte)
{
#if defined(__riscv)
	__asm__ ("addi %0, %1, 3" : "=r" (byte) : "0" (byte));
#else
	__asm__ ("addb $3, %0" : "=q" (byte) : "0" (byte) : "cc");
#endif
	return byte != 1;
}

static int branches(int n)
{
	int count = 0;
again:
	++count;
#if defined(__riscv)
	__asm__ goto ("addi %0, %0, -1\n\tbgtz %0, %l2\n\tbltz %0, %l[negative]"
		      : "+r" (n) : : : again, negative);
#else
	__asm__ goto ("decl %0\n\tjg %l2\n\tjl %l[negative]"
		      : "+r" (n) : : "cc" : again, negative);
#endif
	return count * 10 + n;
negative:
	return count + n;
}

int main(void)
{
	return entry(30) || asm("x") || reg_only(254) || branches(4) != 40 || branches(-2) != -2;
}
