int main(void)
{
	int x = 5;
	int y = x++;
	int z = ++x;
	int w = x--;
	--x;
	return x * 1000 + y * 100 + z * 10 + w;
}
