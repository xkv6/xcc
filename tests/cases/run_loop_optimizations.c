// xcc-flags: -fno-inline -lm
// xcc-run
#include <errno.h>
#include <math.h>
#include <stdio.h>

static int read_value(const int *p) { return *p; }
static int bump(int *p) { return (*p)++; }
static int sum(const int *p, int n)
{
	int total = 0;
	for (int i = 0; i < n; i++)
		total += read_value(p);
	return total;
}
static double norm(double a, double b) { return sqrt(a*a + b*b); }
static double root(double a) { return sqrt(a); }

int main(void)
{
	int v = 4, t = 0;
	if (sum(0, 0) || sum(&v, 10) != 40)
		return 1;
	for (int i = 0; i < 9; i++) {
		t += read_value(&v);
		v++;
	}
	if (t != 72)
		return 2;
	for (int i = 0; i < 8; i++)
		t += bump(&v);
	if (t != 204 || v != 21)
		return 3;
	volatile int *err = &errno;
	*err = 0;
	if (norm(3, -4) != 5 || *err)
		return 4;
	double nan = root(-1);
	if (nan == nan || *err != EDOM)
		return 5;
	*err = 0;
	double result = norm(nan, 1);
	if (result == result || *err)
		return 6;
	puts("ok");
	return 0;
}
