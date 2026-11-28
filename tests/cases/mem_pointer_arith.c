long f(int *p, int *q, int i)
{
	int *r = p + i;
	r++;
	r -= 2;
	return (r - q) + (p < q) + (p == 0) + *(p + 1) + p[2];
}
