/* Entering a loop body through a label: the loop has no entry edge any more. */
int into_loop(int c)
{
	int v = 5;
	goto inside;
	while (c > 0) {
		v = v * 3;
inside:
		v = v + 1;
		c--;
	}
	return v;
}

/* Duff's device: case labels inside a loop inside the switch. */
int duff(int count, int x)
{
	int n = (count + 3) / 4, acc = 0;
	switch (count % 4) {
	case 0: do { acc += x;
	case 3:      acc += x;
	case 2:      acc += x;
	case 1:      acc += x;
		} while (--n > 0);
	}
	return acc;
}

/* Variables declared between the goto and the label are indeterminate. */
int skipped_init(int a)
{
	int x = a;
	{
		int y = x + 1;
		if (y > 3)
			goto done;
		x = y;
	}
	int z = 7;
	x += z;
done:
	return x;
}
