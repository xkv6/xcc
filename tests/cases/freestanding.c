// xcc-flags: --target=x86_64-elf
/* No operating system: freestanding, no Linux macros, xcc's own limits.h and stdint.h. */
#include <stdint.h>
#include <limits.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdalign.h>
#include <stdnoreturn.h>
#include <iso646.h>
#include <float.h>
_Static_assert(__STDC_HOSTED__ == 0, "freestanding");
#if defined(__linux__) || defined(__unix__) || defined(__gnu_linux__)
#error "an OS macro"
#endif
#if !defined(__x86_64__) || !defined(__ELF__)
#error "the target's macros"
#endif
_Static_assert(sizeof(int64_t) == 8 && sizeof(intptr_t) == sizeof(void *), "sizes");
_Static_assert(INT64_MIN < 0 && UINT64_MAX == 18446744073709551615UL && SIZE_MAX == (size_t)-1, "limits");
_Static_assert(INT_MAX == 2147483647 && LONG_MAX == INT64_MAX && CHAR_MIN == -128, "limits.h");
_Static_assert(UINT64_C(1) << 63 == 0x8000000000000000, "constants");
uint32_t f(uint32_t x) { return x * 3; }
