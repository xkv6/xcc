// xcc-flags: -mgeneral-regs-only
struct float_pair { double x, y; };

void use_aggregate(struct float_pair args)
{
	(void)args;
}
