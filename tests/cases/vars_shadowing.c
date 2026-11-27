int main(void)
{
	int x = 1;
	{
		int x = 10;
		x = x + 1;
	}
	return x;
}
