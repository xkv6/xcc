/* Loops over arrays, integer arithmetic. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(void)
{
	enum { N = 20000000 };
	char *composite = malloc(N + 1);
	unsigned long long sum = 0;
	for (int round = 0; round < 3; round++) {
		memset(composite, 0, N + 1);
		for (long i = 2; i * i <= N; i++)
			if (!composite[i])
				for (long j = i * i; j <= N; j += i)
					composite[j] = 1;
		for (long i = 2; i <= N; i++)
			if (!composite[i])
				sum += (unsigned long long)i * (round + 1);
	}
	printf("%llu\n", sum);
	free(composite);
	return 0;
}
