// xcc-run
/* Calling convention: classes of structs (INTEGER/SSE mixes, unions merged per eightbyte, memory), stack arguments, sret, variadic */
#include <stdio.h>
#include <stdarg.h>
struct I2 { long a, b; };
struct D2 { double a, b; };
struct M { int i; float f; double d; };
struct F3 { float a, b, c; };
struct B { char c[24]; };
union U { long l; long double ld; };
struct L { long double v; };
struct I2 i2(struct I2 x) { x.a += x.b; return x; }
struct D2 d2(struct D2 x) { x.a *= x.b; return x; }
struct M m(struct M x) { x.i++; x.f *= 2; x.d -= 1; return x; }
struct F3 f3(struct F3 x) { x.c = x.a + x.b; return x; }
struct B b(struct B x) { x.c[23] = x.c[0]; return x; }
union U u(union U x) { x.l ^= 1; return x; }
struct L l(struct L x) { x.v /= 4; return x; }
long many(int a, long b, short c, char d, long e, int f, long g, int h, double x, double y, double z, double w,
	  double p, double q, double r, double s, double t, float v)
{
	return a + b + c + d + e + f + g + h + (long)(x + y + z + w + p + q + r + s + t + v);
}
double var(int n, ...)
{
	va_list ap;
	va_start(ap, n);
	double s = 0;
	for (int k = 0; k < n; k++) {
		switch (k % 4) {
		case 0: s += va_arg(ap, int); break;
		case 1: s += va_arg(ap, double); break;
		case 2: { struct M x = va_arg(ap, struct M); s += x.i + x.f + x.d; break; }
		default: { struct B x = va_arg(ap, struct B); s += x.c[1]; break; }
		}
	}
	va_end(ap);
	return s;
}
int main(void)
{
	struct I2 a = i2((struct I2){ 3, 4 });
	struct D2 c = d2((struct D2){ 1.5, 4 });
	struct M e = m((struct M){ 1, 1.5f, 10 });
	struct F3 f = f3((struct F3){ 1, 2, 0 });
	struct B g = b((struct B){ { 7, 8 } });
	union U h = u((union U){ .l = 6 });
	struct L k = l((struct L){ 10 });
	printf("%ld %ld | %g %g | %d %g %g | %g | %d %d | %ld | %Lg\n", a.a, a.b, c.a, c.b, e.i, e.f, e.d, f.c, g.c[1], g.c[23],
	       h.l, k.v);
	printf("%ld\n", many(1, 2, 3, 4, 5, 6, 7, 8, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10));
	printf("%g\n", var(8, 1, 2.5, (struct M){ 1, 2, 3 }, (struct B){ { 0, 9 } }, 5, 0.25, (struct M){ 4, 5, 6 },
			   (struct B){ { 0, 1 } }));
	return 0;
}
