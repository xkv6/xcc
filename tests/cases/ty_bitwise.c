int f(int x)
{
	return (x & 0) | (x ^ x) | (x | 0) | ~~x;
}
