/* Compiled in the same process as pp_multi.c: the header is read once, macros start over. */
#define CONFIG_BIG 1
#define FACTOR 10
#include "guarded.h"
counter_t scaled(counter_t v) { return SCALE(v); }
