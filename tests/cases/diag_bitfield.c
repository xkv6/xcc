struct bad {
	float f : 3;
	int w : 33;
	int n : -1;
	int z : 0;
	_Bool b : 2;
	int ok : 4;
	int : 4;
};
int f(struct bad *p)
{
	int *q = &p->ok;
	p->ok = 9;
	return sizeof(p->ok) + *q;
}
int g(void) { struct { unsigned x : 3; } s = { 9 }; return s.x; }
