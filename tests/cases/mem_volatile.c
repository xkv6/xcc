volatile int reg;

int f(void)
{
	reg = 1;
	reg = 2;      /* both stores stay */
	reg;          /* a read that stays */
	return reg + reg;
}
