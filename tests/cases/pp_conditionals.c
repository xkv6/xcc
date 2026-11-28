// xcc-flags: -E -DFROM_CMD=4 -DFLAG -UNOTHING
#if FROM_CMD == 4 && defined FLAG && !defined(NOTHING)
cmd_ok
#endif
#if (1 << 63) < 0 && -1 < 0u == 0 && (0 ? 1 / 0 : 2) == 2 && 0x7fffffffffffffff + 0 > 0
arith_ok
#endif
#if 'A' == 65 && '\n' == 10 && '\377' < 0 && L'\377' > 0
chars_ok
#endif
#if UNDEFINED_THING
bad
#elif UNDEFINED_THING + 1
elif_ok
#else
bad
#endif
#ifdef FLAG
#  if 0
bad
#  elif 0
bad
#  else
nested_ok
#  endif
#endif
#if 0
#error never
#if garbage (
#endif
#else
skip_ok
#endif
#define EMPTY
#define LPAREN (
#define f(x) [x]
f EMPTY (1) f LPAREN 2) __LINE__ __FILE__ __COUNTER__ __COUNTER__ __STDC_VERSION__
#line 100 "renamed.c"
__LINE__ __FILE__
#define str(x) #x
#define xstr(x) str(x)
xstr(__LINE__) str( a  "b\n"  'c' ) _Pragma("once") after_pragma
