// xcc-flags: -Wall -Wextra
int f(int a, unsigned b)
{
	int unused = 5;
	int used = 1;
	return (a < b) + used;
}
