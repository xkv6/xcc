typedef [](const char) text;

void bad_pointer(const char *p)
{
	text s = p;
}

void bad_literal(void)
{
	[](char) s = "immutable";
}

void bad_member(text s)
{
	(void)s.count;
}

void bad_range(int *p)
{
	[](int) s = p[:];
}

void bad_bounds(text s)
{
	text t = s[1.5:];
}

void bad_element(void)
{
	[](void) v;
}
