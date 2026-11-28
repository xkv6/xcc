int f(int x)
{
	int a = _Generic(x, long: 1, short: 2);
	int b = _Generic(x, int: 1, signed int: 2, default: 0, default: 4);
	int c = _Generic(x, void: 1, int: 2);
	int d = _Generic(x, int: 1, default: undeclared_thing);
	return a + b + c + d;
}
