// xcc-flags: -Wall
int f(int x)
{
	goto nowhere;
	if (x)
		goto *x;
	goto ;
dup:
	x++;
dup:
	x--;
unused:
	return x;
}

int g(int x)
{
	switch (x) {
	case 1:
		x = 2;
	case 2:
	}
	{
		goto end;
end:
	}
	{
	l2:
		int y = x;
		return y;
	}
}

int h(void)
{
loop:
	goto loop;
}
