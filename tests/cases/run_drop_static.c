// xcc-run
/* Static functions nothing reaches are left out of the object; the others move (jump tables follow). */
#include <stdio.h>
static int dead_switch(int x)       /* unused, with a jump table */
{
	switch (x) {
	case 0: return 10; case 1: return 11; case 2: return 12; case 3: return 13; case 4: return 14; case 5: return 15;
	default: return -1;
	}
}
static int dead_a(int);
static int dead_b(int x) { return x ? dead_a(x - 1) : dead_switch(x); } /* (dead, though they call each other) */
static int dead_a(int x) { return x ? dead_b(x - 1) : 1; }
static int twice(int x) { return 2 * x; }
static int thrice(int x) { return 3 * x; }
static int (*const table[])(int) = { twice, thrice }; /* (reached through data) */
static int live_switch(int x)       /* after dead code: its table must follow it */
{
	switch (x) {
	case 0: return 20; case 1: return 21; case 2: return 22; case 3: return 23; case 4: return 24; case 5: return 25;
	default: return -2;
	}
}
static int helper(int x) { return live_switch(x % 7) + table[x & 1](x); }
int main(void)
{
	int s = 0;
	for (int i = 0; i < 20; i++)
		s = s * 3 + helper(i);
	printf("%d\n", s);
	return 0;
}
