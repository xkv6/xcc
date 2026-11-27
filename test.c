int square_plus(int x, int y)
{
	int sq = x * x;
	sq += 0;           // folded away
	int r = sq + y;
	{
		int y = 3;     // shadows the parameter
		r = r - y + y; // reassociates back to r
	}
	return r;
}

int main(void)
{
	int a = 3 + 4;
	int b = a * 2;
	a++;
	return a + b + 5 * 6 / 3 + 7;
}
