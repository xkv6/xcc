int f(int b)
{
	return (7 ? -b : -b) ? 100 : b;
}

int g(int b)
{
	return (0 ? b * 2 : b * 2) + (1 ? b : b);
}
