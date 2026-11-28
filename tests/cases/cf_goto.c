/* Forward gotos merge where the label is defined. */
int forward(int x)
{
	int r = 1;
	if (x < 0)
		goto out;
	r = x * 2;
out:
	return r;
}

/* A backward goto makes the label a merge with Phis, like a loop header. */
int backward(int n)
{
	int s = 0, i = 0;
again:
	if (i < n) {
		s += i;
		i++;
		goto again;
	}
	return s;
}

/* Jumping out of nested loops. */
int find(int n)
{
	for (int i = 0; i < n; i++)
		for (int j = 0; j < n; j++)
			if (i * j == 12)
				goto found;
	return -1;
found:
	return 1;
}

/* A label only its own goto reaches is unreachable code. */
int dead_cycle(int x)
{
	return x;
spin:
	x++;
	goto spin;
}
