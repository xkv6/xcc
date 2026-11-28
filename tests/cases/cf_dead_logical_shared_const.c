int f(int b)
{
	if (0)
		b = (short)((b & 1) || (1u << b));
	return b;
}
