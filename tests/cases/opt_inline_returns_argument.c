// xcc-flags: -finline-limit=300
/* An inlined function returning its own parameter: the result is the argument node (was deleted with the arguments). */
unsigned int g2 = -30;
long g0;
short f22(int a, int b)
{
	int i2 = 0;
	while (i2 < 4) { i2++;
		int i3 = 0;
		while (i3 < 3) { i3++;
			b <<= ((i3 % b) >> (g2 != 1));
		}
	}
	int *m5 = &b;
	return a;
}
void f23(int a, int b)
{
	for (int i1 = 0; i1 < 0; i1++)
		g0 = f22((short)(i1), 2.0);
}
