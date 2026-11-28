/* A dense cluster becomes a jump table (one range test, holes to the default), the sparse cases a search. */
int f(int x)
{
	switch (x) {
	case 0: return 10;
	case 1: return 11;
	case 2: return 12;
	case 4: return 14;
	case 5: return 15;
	case 7: return 17;
	case 100: return 1;
	case 1000: return 2;
	default: return -1;
	}
}
