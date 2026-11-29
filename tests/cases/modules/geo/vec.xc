/* Its implementation: the interface (with its macros) is read first. */
module geo::vec;

int calls;

static int count(void) /* geo__vec__count, internal */
{
	return ++calls;
}

v2 add(v2 a, v2 b)
{
	count();
	return (v2){ a.x + b.x, a.y + b.y };
}

int dot(v2 a, v2 b)
{
	count();
	return a.x * b.x + a.y * b.y;
}

int norm2(v2 a)
{
	return SQUARE(a.x) + SQUARE(a.y);
}

void print(v2 a)
{
	printf("(%d, %d)", a.x, a.y);
}
