import mathx::ops as ops;
import extra::tool;
#include <stdio.h>
#include "small.h"
int main(void)
{
	printf("gcd %d lcm %d small %d\n", ops::gcd(12, 18), ops::lcm(4, 6), used_one(1));
	printf("tool %d\n", extra::tool::twice(21));

	return 0;
}
