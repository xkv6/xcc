#include <stdatomic.h>

static atomic_ulong total;
static atomic_ulong product = 1;
static atomic_flag lock = ATOMIC_FLAG_INIT;
static unsigned long protected_total;

void *worker(void *unused)
{
	(void)unused;
	for (unsigned long i = 0; i < 5000; i++) {
		atomic_fetch_add_explicit(&total, 1, memory_order_relaxed);
		product *= 3;
		while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire))
			;
		protected_total++;
		atomic_flag_clear_explicit(&lock, memory_order_release);
	}
	return 0;
}

int verify(void)
{
	unsigned long expect = 1;
	for (int i = 0; i < 20000; i++)
		expect *= 3;
	return total == 20000 && protected_total == 20000 && product == expect;
}
