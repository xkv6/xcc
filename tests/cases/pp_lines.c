/* Diagnostics after constructs that change the line structure point at the right lines. */
#define CALL(a, \
             b) ((a) + \
                 (b))
int f(int x)
{
	int y = CALL(x,
		     x);
#if 0
	skipped;
	skipped;
#endif
	return y + undeclared_one;
}
#include "include/broken.h"
int g(void) { return undeclared_two; }
