unsigned long f(void)
{
	int x = 0;
	return sizeof(char) + sizeof(short) + sizeof x + sizeof(long) + sizeof(long double)
	     + _Alignof(double) + sizeof(x = 5) * 0 + x;  /* sizeof does not evaluate */
}
