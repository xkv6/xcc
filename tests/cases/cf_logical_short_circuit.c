int f(int a)
{
	int x = 0;
	0 && (x = 5);
	1 || (x = 6);
	return x + (a || 1) + (0 && a);
}
