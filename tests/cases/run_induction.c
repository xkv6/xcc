// xcc-run
/* Loops strength-reduced: int indices widened (signed and unsigned tests), VLA strides, steps of 2, down-counting, 64-bit counters */
#include <stdio.h>
static long sum2(int n, int m, int a[n][m]) { long s = 0; for (int i = 0; i < n; i++) for (int j = 0; j < m; j++) s += a[i][j] * (i + 1); return s; }
int main(void)
{
	long t = 0;
	for (int n = 1; n < 9; n++) {
		int m = n + 3;
		int a[n][m];
		for (int i = 0; i < n; i++)
			for (int j = 0; j < m; j++)
				a[i][j] = i * 100 + j;
		double b[n * 3];
		for (unsigned k = 0; k < (unsigned)n * 3; k++) b[k] = k * 0.5;
		for (int k = n * 3 - 1; k >= 0; k--) t += (long)b[k] * k;
		for (int i = 0; i < n; i += 2) t += a[i][m - 1];
		t += sum2(n, m, a);
		for (long i = 0; i < n; i++) t ^= a[i][0] * 7 + i * 13;
	}
	printf("%ld\n", t);
	return 0;
}
