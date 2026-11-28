struct point { int x, y; };
struct node;

int f(int i, struct point *pp, struct node *np, void *vp)
{
	struct point p = { 1, 2 };
	int a[3] = { 1, 2, 3, 4 };
	int *ip = &i;
	long *lp = ip;
	const int *cp = ip;
	int *bad = cp;
	int *num = 5;
	register int r = 0;
	a = a;
	&i = 0;
	(*pp).z = 1;
	pp.x = 2;
	p->x = 3;
	np->next = 0;
	*i = 1;
	i[0] = 1;
	p.yy = 1;
	*vp = 1;
	&r;
	&5;
	return a[1.5] + (ip == lp) + (ip < 3);
}

int g(int a, int b);
int h(void) { return g(1) + g(1, 2, 3) + undeclared_fn(1); }
