void take(int *p);

int f(void)
{
	int x = 1;
	take(&x);
	return x;   /* x escaped: it must be reloaded after the call */
}
