// xcc-flags: --pp-deps -nostdinc tests/cases/include/second.c
/* Each translation unit starts from fresh macros (CONFIG_BIG is not defined here). */
#define FACTOR 2
#include "include/guarded.h"
counter_t scaled(counter_t v) { return SCALE(v) + sizeof(counter_t); }
