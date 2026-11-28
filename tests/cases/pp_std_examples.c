// xcc-flags: -E
#define hash_hash # ## #
#define mkstr(a) # a
#define in_between(a) mkstr(a)
#define join(c, d) in_between(c hash_hash d)
char p[] = join(x, y);
#define t2(x,y,z) x ## y ## z
int j[] = { t2(1,2,3), t2(,4,5), t2(6,,7), t2(8,9,),
 t2(10,,), t2(,11,), t2(,,12), t2(,,) };
#define OBJ_LIKE (1-1)
#define OBJ_LIKE /* white space */ (1-1) /* other */
#define FUNC_LIKE(a) ( a )
#define FUNC_LIKE( a )( /* note the white space */ \
 a /* other stuff on this line
 */ )
#define debug2(...) fprintf(stderr, __VA_ARGS__)
#define showlist(...) puts(#__VA_ARGS__)
#define report(test, ...) ((test)?puts(#test):\
 printf(__VA_ARGS__))
debug2("Flag");
debug2("X = %d\n", x);
showlist(The first, second, and third items.);
report(x>y, "x is %d but y is %d", x, y);
#define F(...) f(0 __VA_OPT__(,) __VA_ARGS__)
F(a, b, c) F() F(EMPTY)
#define e(fmt, ...) printf(fmt, ## __VA_ARGS__)
e("a") e("b", 1)
#if defined(x) && x == 2 && !defined(nothing) && (1 ? 2 : (1/0)) && 0x10 == 16 && 'a' == 97 && -1 < 0 && -1 > 0u
int if_ok;
#elif 1
int if_bad;
#endif
#ifdef nothing
#error not here
#else
int else_ok = __LINE__;
#endif

