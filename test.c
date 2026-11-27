/* A small tour of what xcc compiles today; `make graph` renders it. */

typedef unsigned long size;

enum op { ADD, SUB, MUL };

int apply(enum op op, int x, int y)
{
	switch (op) {
	case ADD: return x + y;
	case SUB: return x - y;
	case MUL: return x * y;
	default: return 0;
	}
}

/* Population count: a loop with unsigned shifts. */
int popcount(unsigned x)
{
	int n = 0;
	while (x) {
		n += x & 1;
		x >>= 1;
	}
	return n;
}

size triangle(size n)
{
	size s = 0;
	for (size i = 1; i <= n; i++)
		s += i;
	return s;
}

double mix(char c, float f, long l)
{
	return c > 'a' && f < 1.5f ? l * 2.0 : -l;
}

int main(void)
{
	const int k = 6;
	int x = k * 7;    /* constants fold through variables */
	if (x > 40)
		x -= 2;
	return x + sizeof(size);
}
