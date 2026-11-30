// xcc-run
#include <stdatomic.h>
static atomic_int c = 1;
static _Atomic(unsigned short) s = 0x8123;
static atomic_flag flag = ATOMIC_FLAG_INIT;
static int data[4];
static int * _Atomic ptr = data;
int main(void) {
	if(atomic_fetch_add_explicit(&c, 3, memory_order_relaxed)!=1) return 1;
	if(c++!=4 || ++c!=6) return 2;
	int old = 6;
	if(!atomic_compare_exchange_strong(&c, &old, 24) || old!=6) return 3;
	if(atomic_compare_exchange_weak(&c, &old, 23) || old!=24) return 4;
	if((c*=3)!=72 || c!=72) return 5;
	if(atomic_fetch_xor(&s, 0x100) != 0x8123 || s != 0x8023) return 6;
	unsigned short es=0x8023;
	if(!atomic_compare_exchange_strong(&s,&es,985) || s!=985) return 7;
	if (atomic_flag_test_and_set(&flag) || !atomic_flag_test_and_set_explicit(&flag,memory_order_acquire)) return 8;
	atomic_flag_clear_explicit(&flag,memory_order_release);
	if (atomic_flag_test_and_set(&flag)) return 9;
	if (atomic_fetch_add(&ptr,1)!=data || ptr!=data+1 || ++ptr!=data+2) return 10;
	atomic_thread_fence(memory_order_seq_cst);
	return 0;
}
