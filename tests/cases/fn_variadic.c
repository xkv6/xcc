typedef __builtin_va_list va_list;

long sum(int n, ...)
{
	va_list ap;
	__builtin_va_start(ap, n);
	long s = 0;
	for (int i = 0; i < n; i++)
		s += __builtin_va_arg(ap, int);
	__builtin_va_end(ap);
	return s;
}

double mixed(int n, ...)
{
	va_list ap, copy;
	__builtin_va_start(ap, n);
	__builtin_va_copy(copy, ap);
	double d = __builtin_va_arg(ap, double);
	long l = __builtin_va_arg(ap, long);
	double again = __builtin_va_arg(copy, double);
	__builtin_va_end(copy);
	__builtin_va_end(ap);
	return d * 10 + l + again + n;
}

static long vsum(int n, va_list ap)
{
	long s = 0;
	while (n--)
		s += __builtin_va_arg(ap, unsigned);
	return s;
}

long outer(int n, ...)
{
	va_list ap;
	__builtin_va_start(ap, n);
	long r = vsum(n, ap);
	__builtin_va_end(ap);
	return r;
}

long t1(int a) { return sum(4, a, a * 2, 3, -1) + sum(0); }
long t2(int a) { return (long)mixed(a, 2.5, (long)a * 3); }
long t3(int a) { return outer(3, a, 5u, 7); }
