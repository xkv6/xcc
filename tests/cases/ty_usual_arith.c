int f(void)
{
	int a = -1;
	unsigned b = 1;
	long c = -1;
	return (a < b) + 2 * (c < b);  /* -1 < 1u is false; long holds all unsigned */
}
