// xcc-run
/* Loads folded into their users (add r, [m]; cmp [m], imm) must not move past stores or calls. */
#include <stdio.h>
static int g = 1;
static void bump(void) { g += 100; }
int f1(int *p, int x) { int t = *p; *p = 5; return x + t; }
int f2(int *p, int x) { int t = *p; bump(); return x + t; }
int f3(int x) { int t = g; bump(); return t * x; }
int f4(long *p, long *q) { long t = *p; *q = 9; return t == 3; }
int f5(int *p) { int t = *p; if (t > 2) return 1; return 0; }
double f6(double *p, double y) { double t = *p; p[0] = 0.5; return y - t; }
int main(void)
{
	int a = 3, b = 4;
	long c = 3;
	double d = 2.25;
	int r1 = f1(&a, 10);
	int r2 = f2(&b, 1);
	int r3 = f3(2);
	int r4 = f4(&c, &c);
	int r5 = f5(&b);
	double r6 = f6(&d, 1);
	printf("%d %d %d %d %d %d %g %d %ld %g\n", r1, a, r2, r3, r4, r5, r6, g, c, d);
	return 0;
}
