int f(void)
{
	int a = 2147483647 + 1;
	long b = 9223372036854775807L * 2;
	unsigned c = 4294967295u + 1u;   /* unsigned arithmetic wraps: no warning */
	return a + b + c;
}
