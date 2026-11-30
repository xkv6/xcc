#include <stdint.h>

#if __riscv_xlen != 64 || defined(__x86_64__) || __STDC_HOSTED__
#error wrong RV64 predefines
#endif
#ifdef EXPECT_V
#if __riscv_v != 1000000
#error expected RVV 1.0
#endif
#endif

struct big { unsigned char a[257]; };
struct pair { long a, b; };
struct odd { unsigned char a[11]; };
static struct big copied;
static volatile unsigned char *observe = copied.a;
static struct big *const pointer = &copied;
static struct big data = { { 123, [256] = 23 } };
static uint64_t volatile v = 1;
static struct pair pair(long a, long b) { return (struct pair){a+b, b-a}; }
static long args(long a,long b,long c,long d,long e,long f,long g,struct pair p,long q)
{
	return a+2*b+3*c+4*d+5*e+6*f+7*g+8*p.a+9*p.b+10*q;
}
static struct odd odd(struct odd p) { p.a[0] += p.a[10]; return p; }
static struct big big(struct big p) { p.a[1] = 22; return p; }
static long cases(int x)
{
	switch (x) {
	case 0: return v+1;
	case 1: return v+12;
	case 2: return v+23;
	case 3: return v+34;
	case 4: return v+45;
	case 5: return v+56;
	case 6: return v+67;
	case 7: return v+78;
	default: return -1;
	}
}
static unsigned char byte_at(const struct big *p, unsigned i) { return p->a[i]; }

static long at(const long *p, int i) { return p[i]; }

static int vla(int n)
{
	int data[n];
	for (int i=0;i<n;i++) data[i]=cases(i);
	return data[4];
}
static int div_checks(long a, long b, unsigned long x, unsigned long y)
{
	return a / b == -5 && a % b == -2 && x / y == 2 && x % y == 1;
}

int main(void)
{
	*pointer = data;
	(void)*observe;
	/* Partial initialization lowers to a clear and individual stores. */
	_Alignas(4096) struct big zeros = { { v } };
	if ((uintptr_t)&zeros % 4096 || byte_at(&zeros, 0) != 1 || byte_at(&zeros, 256))
		return 9;
	if(copied.a[0]!=123 || copied.a[256]!=23) return 1;
	copied=big(data);
	if(copied.a[0]!=123 || copied.a[1]!=22 || copied.a[256]!=23) return 2;
	struct pair p=pair(7,13);
	if(p.a!=20 || p.b!=6) return 3;
	if(args(1,2,3,4,5,6,7,p,10)!=454) return 4;
	struct odd o=odd((struct odd){{11,[10]=23}});
	if(o.a[0]!=34 || o.a[10]!=23) return 5;
	if(vla(7)!=46 || cases(10)!=-1 || cases(6)!=68) return 6;
	long numbers[3] = { 10, 40, 90 };
	if (at(numbers, 2) != 90) return 10;
	uint64_t x=v * 0x8000000000000001ul;
	if (__builtin_clzl(x)!=0 || __builtin_ctzl(x)!=0 || __builtin_popcountl(x)!=2) return 7;
	if (__builtin_bswap64(x)!=0x0100000000000080ul) return 8;
	if (!div_checks(-37, 7, 0xfffffffffffffffful, 0x7ffffffffffffffful))
		return 11;
	return 0;
}
