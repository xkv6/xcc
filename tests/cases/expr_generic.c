int kind(long x)
{
	return _Generic(x, int: 1, long: 2, default: 3);
}
int kind2(char c)
{
	const char *s = "abc";
	int arr[3];
	return _Generic(c, default: 30, char: 10) + _Generic(s, const char *: 100, char *: 200)
		+ _Generic(arr, int *: 1000, default: 0) + _Generic(c + 1, int: 5);
}
int side(int a)
{
	int b = a;
	int r = _Generic(b, double: b++, int: b + 10, default: b--);
	return r * 100 + b;
}
_Static_assert(_Generic(1u, unsigned: 1, default: 0), "ice");
