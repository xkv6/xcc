unsigned f(unsigned x)
{
	unsigned bits = 0;
	do {
		bits++;
		x >>= 1;
	} while (x);
	return bits;
}
