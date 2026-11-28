struct S { int a; long b; char c; };
long g0 = 37;
long g1 = -40;
int f1(int a, int b)
{
	struct S m13 = {  };
	int m14[4] = { g1, 7, 8, (int)m13.b };
	return m14[(unsigned)g0 % 4];
}
