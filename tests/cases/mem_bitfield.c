struct flags {
	unsigned a : 3;
	int b : 5;
	unsigned : 0;
	unsigned c : 7;
	_Bool d : 1;
	long long e : 40;
	unsigned char f : 2;
};

struct flags g = { 5, -3, 100, 1, -123456789012, 3 };

long long size(void) { return sizeof(struct flags) * 100 + _Alignof(struct flags); }

long long read_global(int which)
{
	switch (which) {
	case 0: return g.a;
	case 1: return g.b;
	case 2: return g.c;
	case 3: return g.d;
	case 4: return g.e;
	default: return g.f;
	}
}

long long local(int x, int y)
{
	struct flags s = { .c = 9, .b = 2 };
	s.a = x;
	s.b += y;
	s.e = (long long)x * 1000000;
	s.f++;
	s.d = x & 4;
	long long r = s.a + s.b * 10 + s.c * 1000 + s.d * 7 + s.f * 13;
	return r + s.e;
}

int assign_value(int x)
{
	struct flags s = { 0 };
	int r = (s.b = x);
	int q = s.a++;
	int t = ++s.a;
	return r * 10000 + q * 100 + t + (s.a - 9);
}

struct u { unsigned lo : 4, hi : 4; } ;
int nibbles(int v)
{
	struct u n;
	n.lo = v;
	n.hi = v >> 4;
	return n.hi * 16 + n.lo + sizeof(struct u);
}

int via_pointer(struct flags *p, int v)
{
	p->c = v;
	p->b = -v;
	return p->c + p->b;
}

int ptr_test(int v)
{
	struct flags s = { 1, 2, 3 };
	return via_pointer(&s, v) * 100 + s.a;
}
