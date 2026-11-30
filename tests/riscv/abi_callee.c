#include <stdarg.h>
struct two { long a,b; };
struct big { long a,b,c; };
long consume(va_list a) { return va_arg(a,long); }
long run(long n,...) {
	va_list a,b; va_start(a,n); va_copy(b,a);
	long s=va_arg(a,long); if(s!=consume(b)) return -1;
	for(int i=1;i<n;i++) s+=va_arg(a,long);
	struct two t=va_arg(a,struct two);
	struct big g=va_arg(a,struct big);
	double f=va_arg(a,double);
	va_end(a);va_end(b);
	return s+t.a+t.b+g.a+g.b+g.c+(long)f;
}


unsigned char narrow(unsigned char a, unsigned short b)
{
	return a + b;
}

struct two pair(long a, long b)
{
	return (struct two) { a + b, b - a };
}

float mix(float a, double b)
{
	return a * (float)b + (float)(-b + 2.0);
}
