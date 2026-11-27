int f(int a)
{
	for (;;) {
		if (a > 100)
			return a;
		a = a * 2;
	}
}
