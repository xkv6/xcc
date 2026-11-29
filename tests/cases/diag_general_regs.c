// xcc-flags: -mgeneral-regs-only
/* Kernel code: floating point is an error wherever it comes from. */
double half(double x) { return x / 2; }
int scaled(int a) { return (int)(a * 1.5); }
static float ratio = 0.5f; /* (data is fine: never in a register) */
int ok(int a) { return a + 1; }
int convert(long n) { return n > 1e9; }
static inline double twice(double d) { return d * 2; }
int indirect(int a) { return (int)twice(a); }
