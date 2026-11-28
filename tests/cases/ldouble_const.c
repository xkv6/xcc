/* long double constants keep their 80-bit value; arithmetic on them folds at full precision. */
long double third(void) { return 1.0L / 3; }
long double scale(long double x) { return x * 0.1L; }
double narrow(void) { return (double)(1.0L / 3); }
