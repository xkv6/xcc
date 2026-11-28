int g;

int f(int a)
{
	g = 1;
	g = a;    /* the first store is dead */
	int t[2];
	t[0] = a; /* a write-only local: removed */
	return g;
}
