// xcc-run
/* switch lowering: jump tables for dense clusters (holes, fallthrough), binary search, chains; signed, unsigned, long selectors */
#include <stdio.h>
int f(int x)
{
	switch (x) {
	case 0: return 10;
	case 1: return 11;
	case 2: return 12;
	case 4: return 14;
	case 5: return 15;
	case 7: return 17;
	case 100: return 1;
	default: return -1;
	}
}
long g(unsigned char c) { switch (c) { case 'a': case 'e': case 'i': case 'o': case 'u': return 1; case 'y': return 2; case 255: return 3; } return 0; }
int h(long x) { int r = 0; switch (x) { case -3: r += 1; case -2: r += 2; case -1: r += 4; break; case 0: r = 9; case 1: r *= 3; default: r--; } return r; }
int main(void)
{
	long s = 0;
	for (int i = -5; i < 300; i++) s = s * 3 + f(i) + g((unsigned char)i) * 7 + h(i - 2);
	printf("%ld\n", s);
	return 0;
}
