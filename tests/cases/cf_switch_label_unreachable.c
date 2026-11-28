/* Unreachable code: a label looped by goto around a switch on a constant with a Duff's device (crashed the scheduler: Phis kept alive by moved pins). */
unsigned long long f26(int a, int b)
{
	if (0) {
		{ int i2 = 0;
		L3: i2++;
			{ int i4 = 0; switch (0) {
			case -1: do { i4++;
			case 4: ;
			} while (i4 < 2); } }
			if (i2 < 3) goto L3;
		}
	}
	return 1;
}
