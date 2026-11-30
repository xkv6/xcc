#include <xcc/kernel.h>

struct frame {
	unsigned long ip, cs, flags, sp, ss;
};

extern void enter_interrupt(void (*entry)(struct frame *), unsigned long error);
static unsigned long code;

XCC_INTERRUPT static void timer(struct frame *frame)
{
	if (frame->ip && frame->sp && (frame->cs & 3) == 3)
		code += 4;
}

static void fault(struct frame *frame, unsigned long error) XCC_INTERRUPT;
static void fault(struct frame *frame, unsigned long error)
{
	if (frame->ip && frame->sp)
		code += error;
}

int main(void)
{
	enter_interrupt(timer, 0);
	enter_interrupt((void (*)(struct frame *))fault, 12);
	return code != 16;
}
