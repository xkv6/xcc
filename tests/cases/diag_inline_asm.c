void missing_label(void)
{
	__asm__ goto ("" : : : : missing);
}

void bad_section(void)
{
	int x __attribute__((section(".local")));
}

int placed __attribute__((section(".first")));
int placed __attribute__((section(".second")));
