// xcc-flags: -finline-limit=400 -lm
// xcc-run
/* Inlining (with a high limit): several returns, loops, structs in and out, calls inside, recursion, globals, switches, no return. */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
struct P { long x, y; };
struct B { char c[24]; };
static int g = 3;
static int sign(int v) { if (v < 0) return -1; if (v > 0) return 1; return 0; }
static long sum(const int *a, int n) { long s = 0; for (int i = 0; i < n; i++) s += a[i] * (i + 1); return s; }
static struct P add(struct P a, struct P b) { struct P r = { a.x + b.x, a.y * b.y }; return r; }
static struct B fill(char c) { struct B b; for (int i = 0; i < 24; i++) b.c[i] = (char)(c + i); return b; }
static int fact(int n) { return n <= 1 ? 1 : n * fact(n - 1); }
static int bump(void) { return ++g; }
static int classify(int k) { switch (k) { case 0: return 10; case 1: case 2: return 20; case 3: return 30; case 4: return 40; default: return -1; } }
static double norm(double x, double y) { return sqrt(x * x + y * y); }
static void fail(const char *m) { puts(m); exit(3); }
static int checked(int v) { if (v > 1000) fail("too big"); return v * 2; }
static int nested(int v) { return checked(v + 1) + sign(v) + classify(v & 7); }
int main(void)
{
	int a[5] = { 4, -2, 9, 0, 7 };
	long t = 0;
	for (int i = -3; i < 4; i++)
		t += sign(i) * 10 + classify(i + 1);
	t += sum(a, 5);
	struct P p = add((struct P){ 1, 2 }, (struct P){ 30, 40 });
	struct B b = fill('a');
	t += p.x + p.y + b.c[23] + fact(6) + bump() + bump() + g;
	printf("%ld %.6f %d %d\n", t, norm(3, 4), nested(5), nested(-9));
	return checked(2000);
}
