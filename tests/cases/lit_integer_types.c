unsigned long long f(void)
{
	return sizeof 2147483647 + sizeof 2147483648 + sizeof 0xffffffff + sizeof 1u + sizeof 1ll * 100;
}
