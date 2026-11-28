// xcc-run
/* long double: x87 arithmetic, conversions, passing in memory, st0 results, va_arg, static data */
#include <stdio.h>
#include <stdarg.h>
#include <float.h>
#include <string.h>
long double add(long double a, long double b) { return a + b; }
long double mix(int i, long double a, double d, long double b, float f) { return a * i - b / d + f; }
struct L { long double v; };
struct L wrap(long double v) { struct L l = { v * 2 }; return l; }
struct P { long double v; int k; };
struct P pair(struct P p) { p.v += p.k; p.k++; return p; }
long double sum(int n, ...)
{
	va_list ap;
	va_start(ap, n);
	long double s = 0;
	for (int i = 0; i < n; i++)
		s += va_arg(ap, long double);
	va_end(ap);
	return s;
}
long double g = 0.1L;
long double arr[3] = { 1.5L, -2.25L, 1e300L * 1e300L };
static long double third(void) { return 1.0L / 3; }
int main(void)
{
	long double x = 0.1L, y = 3;
	printf("%.21Lg %.21Lg\n", x, g);
	printf("%.21Lg\n", add(x, y));
	printf("%.21Lg\n", mix(3, x, 2.5, y, 0.5f));
	printf("%.21Lg\n", wrap(x).v);
	struct P p = { 1.25L, 4 };
	p = pair(p);
	printf("%.21Lg %d\n", p.v, p.k);
	printf("%.21Lg\n", sum(4, 1.0L, x, y, (long double)7));
	printf("%.21Lg %.21Lg %.21Lg\n", arr[0], arr[1], arr[2]);
	printf("%.21Lg %.21Lg\n", third(), 1.0L / 3);
	long long i = (long long)(y * 1e15L);
	unsigned long long u = (unsigned long long)(y * 4e18L);
	unsigned long long u2 = (unsigned long long)(y * 1e18L);
	int k = (int)-y;
	printf("%lld %llu %llu %d\n", i, u, u2, k);
	unsigned long long big = 18446744073709551615ull;
	long double fb = big, fs = -5ll;
	printf("%.21Lg %.21Lg %.21Lg\n", fb, fs, (long double)4000000000u);
	double d = (double)x;
	float f = (float)x;
	printf("%.17g %.9g\n", d, f);
	printf("%d %d %d %d\n", x < y, x == y, x >= y, x != x);
	long double nan = 0.0L / 0.0L * y;
	printf("%d %d %d\n", nan == nan, nan < 1, nan != nan);
	printf("%Lg %d %d\n", -x, LDBL_MANT_DIG, (int)sizeof(long double));
	long double acc = 1;
	for (int j = 0; j < 70; j++)
		acc = acc * 2 + (j & 1);
	printf("%.25Lg\n", acc);
	long double vals[8];
	for (int j = 0; j < 8; j++) vals[j] = j * 0.5L;
	long double t = 0;
	for (int j = 0; j < 8; j++) t += vals[j] * vals[7 - j];
	printf("%.21Lg %d\n", t, !x);
	printf("%.21Lg %.21Lg\n", LDBL_MAX, LDBL_EPSILON);
	return 0;
}
