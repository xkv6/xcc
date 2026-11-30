// xcc-flags: -fno-inline
// xcc-run
#include <stdio.h>

static void update(double *p, double k)
{
	p[0] += k * p[2];
	p[1] += k * p[3];
}

static void overlap(double *dst, const double *src, double k)
{
	dst[0] = k * src[0];
	dst[1] = k * src[1];
}

static void observe(volatile double *dst, const volatile double *src)
{
	dst[0] = src[0];
	dst[1] = src[1];
}

int main(void)
{
	_Alignas(16) double a[6] = { 77, 2, -3, 4, 5, 99 };
	update(a + 1, 2);
	if (a[0] != 77 || a[1] != 10 || a[2] != 7 || a[5] != 99)
		return 1;
	overlap(a + 2, a + 1, -2);
	if (a[2] != -20 || a[3] != 40)
		return 2;
	observe(a + 2, a + 1);
	if (a[2] != 10 || a[3] != 10)
		return 3;
	puts("ok");
	return 0;
}
