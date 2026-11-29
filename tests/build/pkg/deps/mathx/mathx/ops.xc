module mathx::ops;
#include <stdio.h>

void report(void);             /* (never used by the app) */

const int primes[8] = { 2, 3, 5, 7, 11, 13, 17, 19 };
static const char *banner = "mathx report";

static int helper(int x) /* only for report */
{
	return x * primes[x & 7];
}

int gcd(int a, int b)
{
	while (b) {
		int t = a % b;
		a = b;
		b = t;
	}
	return a;
}

int lcm(int a, int b)
{
	return a / gcd(a, b) * b;
}

void report(void)
{
	puts(banner);
	printf("%d\n", helper(3));
}
