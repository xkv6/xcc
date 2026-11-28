long sum_squares(int n)
{
	int a[n];
	for (int i = 0; i < n; i++)
		a[i] = i * i;
	long s = 0;
	for (int i = 0; i < n; i++)
		s += a[i];
	return s + sizeof(a);
}

long matrix(int n, int m)
{
	int g[n][m];
	for (int i = 0; i < n; i++)
		for (int j = 0; j < m; j++)
			g[i][j] = i * 10 + j;
	int (*row)[m] = g + 1;
	return g[n - 1][m - 1] + row[0][1] + sizeof(g) + sizeof(g[0]) * 1000 + (&g[n - 1] - &g[0]) * 100000;
}

static long trace(int n, int a[n][n])
{
	long t = 0;
	for (int i = 0; i < n; i++)
		t += a[i][i];
	return t;
}

long call_trace(int n)
{
	int sq[n][n];
	for (int i = 0; i < n; i++)
		for (int j = 0; j < n; j++)
			sq[i][j] = i == j ? i + 1 : 99;
	return trace(n, sq);
}

long in_loop(int n)
{
	long total = 0;
	for (int k = 1; k <= n; k++) {
		char buf[k];
		for (int i = 0; i < k; i++)
			buf[i] = (char)i;
		if (k == 3)
			continue;
		total += buf[k - 1] + sizeof buf;
	}
	return total;
}

typedef long row_t;
long typedef_vla(int n)
{
	typedef row_t vec[n + 1];
	vec v;
	n++;
	v[0] = sizeof(vec);
	return v[0] + n;
}
