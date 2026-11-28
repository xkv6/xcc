int f(void)
{
	int a[3] = { 1, 2, 3 };
	a[1] = 10;
	return a[0] + a[1] + a[2];
}
