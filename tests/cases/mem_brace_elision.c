int f(void)
{
	int m[2][2] = { 1, 2, 3, 4 };
	struct { int a[2]; int b; } s = { 5, 6, 7 };
	return m[1][0] + s.a[1] + s.b;
}
