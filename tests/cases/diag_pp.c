#define A 1
#define A 2
#define B(x) #y
#define C(x) x ##
#define D(x, y) x y
D(1)
D(1, 2, 3)
#if 1 / 0
#endif
#if 1 +
#endif
#else
#endif
#if 1
#else
#elif 1
#endif
#bogus
#define
#define 3
#undef __FILE__
#warning this is a warning
#error this is an error
#ifdef A
