int f(int n, int k)
{
	int s = 0;
	int c = 5;
	for (int i = 0; i < n; i++)
		s += c * k;   /* c is invariant: its loop Phi disappears */
	return s;
}
