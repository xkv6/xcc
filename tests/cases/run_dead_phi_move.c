// xcc-flags: -w
// xcc-run
/* A Phi nothing reads shared its register with a live one: its move (in the same parallel copy) clobbered the other (b read as 0). Reduced from the native fuzzer. */
struct S { int a; long b; char c; };
long g0 = -20;
unsigned int g1 = -30;
int f22(int a, int b)
{
	{
	}
	return (100 % 1u);
}
short f23(int a, int b)
{
	if (((unsigned int)(g0) ? ~(g1) : !(a))) {
		struct S m1 = { (5l <= (unsigned int)(5l)), ((a + -1.25) - 4000000000u), (unsigned long long)(-(4000000000u)) };
		switch (((unsigned int)(0.5) == (a ? m1.c : m1.a))) {
		case 4: {
			{ int i3 = 0;
				{
					b = f22(a, (unsigned short)(g1));
				}
			}
			break; }
		}
	}
	switch ((g1 ^ (g1 | 100))) {
	case -2: {
		{ int i11 = 0; do { i11++;
			int *m13 = &a;
			{
			}
		} while (i11 < 1); }
		{ int i17 = 0; do { i17++;
			b--;
		} while (i17 < 2); }
		break; }
	}
	{ int i18 = 0; switch (~((-3))) {
	case 1: do { i18++;
	case 2:
		{
			{
			}
		}
	} while (i18 < 2); } }
	struct S m24 = { (((-3) * 0) > (char)(b)), b, (7 | a) };
	for (int i25 = 0; i25 < 3; i25++) {
		{
		}
	}
	{ int i27 = 0; do { i27++;
		if (a) {
		}
	} while (i27 < 0); }
	return (g1 + (m24.b ? (unsigned long long)(m24.c) : (g0 ? g1 : m24.a)));
}
#include <stdio.h>
int main(void) { printf("%d\n", f23(-2, 4)); return 0; }
