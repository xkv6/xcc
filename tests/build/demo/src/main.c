#include <stdio.h>
#include "util.h"
#define STR2(x) #x
#define STR(x) STR2(x)
int main(int argc, char **argv)
{
#ifdef LOUD
	printf("%s, %s! %d %.1f\n", STR(GREETING), argc > 1 ? argv[1] : "?", util_square(7), util_norm(3, 4));
#else
	printf("%s %s %d %.1f\n", STR(GREETING), argc > 1 ? argv[1] : "?", util_square(7), util_norm(3, 4));
#endif
	return 0;
}
