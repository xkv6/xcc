// xcc-run
/* Locals aligned beyond the 16-byte frame (_Alignas 32..256): addressed through a rounded-up register */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
struct V { _Alignas(32) double d[4]; };
static int ok(const void *p, unsigned a) { return ((uintptr_t)p & (a - 1)) == 0; }
double dot(struct V a, struct V b) { double s = 0; for (int i = 0; i < 4; i++) s += a.d[i] * b.d[i]; return s; }
int f(int n)
{
	_Alignas(64) char buf[100];
	_Alignas(128) int big[3] = { n, n + 1, n + 2 };
	struct V v = { { 1, 2, 3, n } }, w[2];
	memset(buf, n, sizeof buf);
	w[0] = v;
	w[1] = v;
	char *p = n > 2 ? buf : (char *)big;
	int r = ok(buf, 64) + ok(big, 128) * 2 + ok(&v, 32) * 4 + ok(&w[1], 32) * 8;
	return r * 1000 + buf[99] + big[2] + (int)dot(w[0], w[1]) + p[0];
}
int main(void)
{
	char pad[3];
	(void)pad;
	for (int n = 1; n < 5; n++)
		printf("%d\n", f(n));
	_Alignas(256) long z = 5;
	printf("%d %ld\n", ok(&z, 256), z);
	return 0;
}
