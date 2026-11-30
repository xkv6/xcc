// xcc-run
#include <xcc/kernel.h>

static int x;
static int read_after(int value)
{
	x = value;
	__asm__ __volatile__ ("" ::: "memory");
	xcc_cpu_relax();
	xcc_io_fence();
	return x;
}

int main(void)
{
	if (read_after(37) != 37)
		__builtin_trap();
	return 0;
}
