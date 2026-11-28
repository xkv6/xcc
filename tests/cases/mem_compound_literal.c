struct pt { int x, y; };
int *gp = (int[]){ 10, 20, 30 };
struct pt *gs = &(struct pt){ 7, 8 };

int sum(int a)
{
	int *p = (int[]){ a, a + 1, a + 2 };
	return p[0] + p[1] + p[2];
}

int member(int a)
{
	return (struct pt){ .y = a, .x = 2 }.y * (struct pt){ 3, 4 }.x;
}

int globals(int i)
{
	return gp[i % 3] + gs->x;
}

int scalar(int a)
{
	int *q = &(int){ a * 2 };
	*q += 1;
	return *q;
}

int chars(int i)
{
	char s[] = "hello, world";
	char t[20] = "abc";
	return s[i % 12] + t[i % 20];
}

int *leak(void)
{
	return (int[]){ 1 };
}

int *ok_static(void)
{
	return gp;
}
