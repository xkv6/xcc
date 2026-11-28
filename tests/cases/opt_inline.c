// xcc-flags: -finline-limit=60
/* Inlining: functions defined earlier are instantiated at their calls; constants propagate (through a function pointer too). */
int twice(int x) { return 2 * x; }
int apply(int (*f)(int), int v) { return f(v) + (*f)(v); }
int use(void) { return apply(twice, 5) + apply(&twice, 1); }
