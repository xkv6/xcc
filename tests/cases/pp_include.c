// xcc-flags: --pp-deps -nostdinc -Wall
#define FACTOR 3
#include "include/guarded.h"
#include "include/guarded.h"
#include "include/once.h"
#include "include/once.h"
#include "include/inner.h"
#if __has_include("include/once.h") && !__has_include(<no_such_header.h>)
#define HAS 1
#endif

counter_t scaled(counter_t v)
{
	return SCALE(v) + once_value + INNER + HAS;
}
