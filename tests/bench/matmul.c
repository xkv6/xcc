/* Floating-point loop nests (doubles), 2-D indexing. */
#include <stdio.h>
#include <stdlib.h>
enum { N = 320 };
static double a[N][N], b[N][N], c[N][N];
int main(void)
{
	for (int i = 0; i < N; i++)
		for (int j = 0; j < N; j++) {
			a[i][j] = (double)(i * 7 + j) / N;
			b[i][j] = (double)(i - j * 3) / N;
		}
	for (int r = 0; r < 3; r++)
		for (int i = 0; i < N; i++)
			for (int j = 0; j < N; j++) {
				double s = 0;
				for (int k = 0; k < N; k++)
					s += a[i][k] * b[k][j];
				c[i][j] = s + r;
			}
	double t = 0;
	for (int i = 0; i < N; i++)
		for (int j = 0; j < N; j++)
			t += c[i][j] * (i ^ j);
	printf("%.6f\n", t);
	return 0;
}
