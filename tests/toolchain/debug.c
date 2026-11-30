struct pair { int first; long second; };

int state __attribute__((section(".kernel.data"))) = 5;
_Alignas(32) static int bss __attribute__((section(".bss.kernel")));
static _Thread_local int tls __attribute__((section(".tbss.kernel")));
static const int version __attribute__((section(".kernel.rodata"))) = 1;

static int unused(void) { return 99; }

int sum(int arg) __attribute__((section(".kernel.text")));
int sum(int arg)
{
	struct pair q = { arg, 19 };
	int copy = q.first + state;
	return copy + q.second;
}

int check_sections(int arg)
{
	return sum(arg) + bss + tls + version;
}
