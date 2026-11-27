enum color { RED, GREEN = 5, BLUE };
enum { NEG = -2 };

int f(enum color c)
{
	enum color d = BLUE;
	return c + d + NEG + sizeof(enum color);
}
