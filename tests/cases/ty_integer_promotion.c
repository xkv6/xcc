int f(void)
{
	unsigned char c = 255;
	c++;                       /* wraps to 0 */
	signed char s = 127;
	return c + s + (char)300;  /* 0 + 127 + 44 */
}
