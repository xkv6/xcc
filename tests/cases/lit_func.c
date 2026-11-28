int strlen_func(void)
{
	const char *s = __func__;
	int n = 0;
	while (s[n]) n++;
	return n * 100 + sizeof(__func__) + s[0];
}
