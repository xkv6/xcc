/* Recursion, comparisons, swaps through pointers: quicksort and a merge sort. */
#include <stdio.h>
#include <stdlib.h>
static void quick(int *a, long lo, long hi)
{
	while (lo < hi) {
		int p = a[lo + (hi - lo) / 2];
		long i = lo, j = hi;
		while (i <= j) {
			while (a[i] < p) i++;
			while (a[j] > p) j--;
			if (i <= j) { int t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; }
		}
		if (j - lo < hi - i) { quick(a, lo, j); lo = i; } else { quick(a, i, hi); hi = j; }
	}
}
static void merge(unsigned *a, unsigned *tmp, long n)
{
	if (n < 2) return;
	long h = n / 2;
	merge(a, tmp, h);
	merge(a + h, tmp, n - h);
	long i = 0, j = h, k = 0;
	while (i < h && j < n) tmp[k++] = a[i] <= a[j] ? a[i++] : a[j++];
	while (i < h) tmp[k++] = a[i++];
	while (j < n) tmp[k++] = a[j++];
	for (k = 0; k < n; k++) a[k] = tmp[k];
}
int main(void)
{
	enum { N = 3000000 };
	int *a = malloc(N * sizeof(int));
	unsigned *b = malloc(N * sizeof(unsigned)), *t = malloc(N * sizeof(unsigned));
	unsigned s = 12345;
	for (long i = 0; i < N; i++) { s = s * 1103515245u + 12345u; a[i] = (int)(s >> 1) - (1 << 30); b[i] = s; }
	quick(a, 0, N - 1);
	merge(b, t, N);
	unsigned long long h = 0;
	for (long i = 0; i < N; i += 997) h = h * 31 + (unsigned)a[i] + b[i];
	printf("%llu %d\n", h, a[0] <= a[N - 1] && b[0] <= b[N - 1]);
	return 0;
}
