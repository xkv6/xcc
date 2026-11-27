int f(int p)
{
	int a;
	int b = (a = p + 1) * 2;
	return b - a;
}
