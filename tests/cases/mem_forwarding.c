int f(void)
{
	int x = 5;
	int *p = &x;
	*p = 7;
	return x;
}
