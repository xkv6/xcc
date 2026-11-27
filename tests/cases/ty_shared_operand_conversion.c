int f(int a, int b)
{
	int c = a < b;
	return ((short)c != (unsigned short)c) + (a ? (short)c : (unsigned short)c);
}
