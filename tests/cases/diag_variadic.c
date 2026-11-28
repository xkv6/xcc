typedef __builtin_va_list va_list;
struct big { int a[4]; };
int fixed(int a)
{
	va_list ap;
	__builtin_va_start(ap, a);
	return 0;
}
int var(int a, int b, ...)
{
	va_list ap;
	int x = 3;
	__builtin_va_start(ap, a);
	char c = __builtin_va_arg(ap, char);
	struct big s = __builtin_va_arg(ap, struct big);
	__builtin_va_start(x, b);
	__builtin_va_end(ap);
	return c + __builtin_va_bogus(ap);
}
