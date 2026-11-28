struct point { int x, y; };

struct point make(int x, int y)
{
	struct point r = { .y = y, .x = x };
	return r;
}

int dist2(struct point p, struct point q)
{
	int dx = p.x - q.x, dy = p.y - q.y;
	return dx * dx + dy * dy;
}

int use(int a)
{
	struct point p = make(a, 2), q;
	q = p;
	q.y += 1;
	return dist2(p, q);
}
