int counter;
void tick(void);

int f(void)
{
	int local = 1;
	int *lp = &local;
	tick();
	return *lp + counter;   /* local is reloaded from nowhere, counter is reloaded */
}
