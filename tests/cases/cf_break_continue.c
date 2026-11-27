int f(int n)
{
	int s = 0;
	for (int i = 0; i < n; i++) {
		if (i == 3)
			continue;
		if (i > 7)
			break;
		s += i;
	}
	return s;
}
