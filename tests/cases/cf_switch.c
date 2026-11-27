int f(int x)
{
	int r = 0;
	switch (x) {
	case 1:
		r = 10;
		break;
	case 2:
	case 3:
		r = 20;   /* falls through */
	case 4:
		r += 1;
		break;
	default:
		r = -1;
	}
	return r;
}
