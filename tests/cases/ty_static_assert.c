_Static_assert(sizeof(long) == 8, "LP64");
_Static_assert(1 + 1 == 2);

int f(void)
{
	_Static_assert(sizeof(int) == 4, "int is 32 bits");
	return 0;
}
