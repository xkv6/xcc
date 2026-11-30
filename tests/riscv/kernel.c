#include <stdatomic.h>
#include <xcc/kernel.h>

static atomic_ulong counter;
static unsigned long traps;
extern unsigned long raise_trap(void);

static void trap(void) XCC_MACHINE_INTERRUPT;
static void trap(void)
{
	traps++;
	xcc_write_csr(0x341, xcc_read_csr(0x341) + 4); /* skip ecall */
}

XCC_SUPERVISOR_INTERRUPT static void supervisor_trap(void)
{
	traps++;
	xcc_write_csr(0x141, xcc_read_csr(0x141) + 4);
}

extern unsigned long raise_supervisor_trap(void);

static atomic_int start, finished;
static atomic_flag lock = ATOMIC_FLAG_INIT;
static unsigned long locked_total;

static void count(void)
{
	for (unsigned n = 0; n < 500; n++) {
		atomic_fetch_add_explicit(&counter, 1, memory_order_relaxed);
		while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire))
			xcc_cpu_relax();
		locked_total++;
		atomic_flag_clear_explicit(&lock, memory_order_release);
	}
}

void kernel_secondary(void)
{
	while (!atomic_load_explicit(&start, memory_order_acquire))
		xcc_cpu_relax();
	count();
	atomic_store_explicit(&finished, 1, memory_order_release);
}


int kernel_main(void)
{
	xcc_write_csr(0x305, (unsigned long)trap);
	if (raise_trap() != 164 || traps != 1)
		return 0x53333;
	xcc_set_csr(0x100, 2);
	unsigned long flags = xcc_irq_save();
	if (!(flags & 2) || (xcc_read_csr(0x100) & 2))
		return 0x13333;
	xcc_irq_restore(flags);
	if (!(xcc_read_csr(0x100) & 2))
		return 0x23333;

	xcc_irq_disable();
	xcc_write_csr(0x140, 0x10);
	if (xcc_set_csr(0x140, 2) != 0x10 || xcc_clear_csr(0x140, 0x10) != 0x12 ||
	    xcc_read_csr(0x140) != 2)
		return 0x33333;
	xcc_sfence_vma(0, 0);
	xcc_fence_i();
	xcc_io_fence();
	if (atomic_fetch_add(&counter, 32) || counter != 32)
		return 0x43333;
	atomic_store_explicit(&start, 1, memory_order_release);
	count();
	while (!atomic_load_explicit(&finished, memory_order_acquire))
		xcc_cpu_relax();
	if (counter != 1032 || locked_total != 1000)
		return 0x63333;
	xcc_write_csr(0x105, (unsigned long)supervisor_trap);
	if (raise_supervisor_trap() != 164 || traps != 2)
		return 0x73333;
	return 0x5555;
}
