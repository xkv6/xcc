/* A header with an include guard: entered once, then skipped by the guard. */
#ifndef GUARDED_H
#define GUARDED_H
#ifdef CONFIG_BIG
typedef long counter_t;
#else
typedef int counter_t;
#endif
#define SCALE(x) ((x) * FACTOR)
counter_t scaled(counter_t v);
#endif
