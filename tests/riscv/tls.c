static _Thread_local unsigned long initial = 19;
static _Thread_local unsigned long zero;
_Alignas(32) static unsigned char cpu_tls[2][64];

extern const unsigned char tls_start[], tls_data_end[];
extern void set_tp(void *);

int main(void)
{
	for (int i = 0; i < 2; i++)
		for (unsigned long n = 0; n < (unsigned long)(tls_data_end - tls_start); n++)
			cpu_tls[i][n] = tls_start[n];
	set_tp(cpu_tls[0]);
	if (initial != 19 || zero != 0)
		return 1;
	zero = 42;
	initial = 10;
	set_tp(cpu_tls[1]);
	if (initial != 19 || zero != 0)
		return 2;
	zero = 11;
	set_tp(cpu_tls[0]);
	return initial != 10 || zero != 42;
}
