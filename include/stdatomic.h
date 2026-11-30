#ifndef _XCC_STDATOMIC_H
#define _XCC_STDATOMIC_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
	memory_order_relaxed = __ATOMIC_RELAXED,
	memory_order_consume = __ATOMIC_CONSUME,
	memory_order_acquire = __ATOMIC_ACQUIRE,
	memory_order_release = __ATOMIC_RELEASE,
	memory_order_acq_rel = __ATOMIC_ACQ_REL,
	memory_order_seq_cst = __ATOMIC_SEQ_CST
} memory_order;

typedef _Atomic _Bool atomic_bool;
typedef _Atomic char atomic_char;
typedef _Atomic signed char atomic_schar;
typedef _Atomic unsigned char atomic_uchar;
typedef _Atomic short atomic_short;
typedef _Atomic unsigned short atomic_ushort;
typedef _Atomic int atomic_int;
typedef _Atomic unsigned int atomic_uint;
typedef _Atomic long atomic_long;
typedef _Atomic unsigned long atomic_ulong;
typedef _Atomic long long atomic_llong;
typedef _Atomic unsigned long long atomic_ullong;
typedef _Atomic(__CHAR16_TYPE__) atomic_char16_t;
typedef _Atomic(__CHAR32_TYPE__) atomic_char32_t;
typedef _Atomic wchar_t atomic_wchar_t;
typedef _Atomic int_least8_t atomic_int_least8_t;
typedef _Atomic uint_least8_t atomic_uint_least8_t;
typedef _Atomic int_least16_t atomic_int_least16_t;
typedef _Atomic uint_least16_t atomic_uint_least16_t;
typedef _Atomic int_least32_t atomic_int_least32_t;
typedef _Atomic uint_least32_t atomic_uint_least32_t;
typedef _Atomic int_least64_t atomic_int_least64_t;
typedef _Atomic uint_least64_t atomic_uint_least64_t;
typedef _Atomic int_fast8_t atomic_int_fast8_t;
typedef _Atomic uint_fast8_t atomic_uint_fast8_t;
typedef _Atomic int_fast16_t atomic_int_fast16_t;
typedef _Atomic uint_fast16_t atomic_uint_fast16_t;
typedef _Atomic int_fast32_t atomic_int_fast32_t;
typedef _Atomic uint_fast32_t atomic_uint_fast32_t;
typedef _Atomic int_fast64_t atomic_int_fast64_t;
typedef _Atomic uint_fast64_t atomic_uint_fast64_t;
typedef _Atomic intptr_t atomic_intptr_t;
typedef _Atomic uintptr_t atomic_uintptr_t;
typedef _Atomic size_t atomic_size_t;
typedef _Atomic ptrdiff_t atomic_ptrdiff_t;
typedef _Atomic intmax_t atomic_intmax_t;
typedef _Atomic uintmax_t atomic_uintmax_t;
typedef atomic_bool atomic_flag;

#if defined(__x86_64__) || defined(__riscv_atomic)
#define _XCC_ATOMIC_LOCK_FREE 2
#else
#define _XCC_ATOMIC_LOCK_FREE 0
#endif
#define ATOMIC_BOOL_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_CHAR_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_CHAR16_T_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_CHAR32_T_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_WCHAR_T_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_SHORT_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_INT_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_LONG_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_LLONG_LOCK_FREE _XCC_ATOMIC_LOCK_FREE
#define ATOMIC_POINTER_LOCK_FREE _XCC_ATOMIC_LOCK_FREE

#define ATOMIC_VAR_INIT(v) (v)
#define ATOMIC_FLAG_INIT 0
#define atomic_init(p, v) __atomic_store_n((p), (v), memory_order_relaxed)
#define atomic_is_lock_free(p) ((void)(p), _XCC_ATOMIC_LOCK_FREE == 2)
#define kill_dependency(v) (v)

#define atomic_load_explicit(p, m) __atomic_load_n((p), (m))
#define atomic_store_explicit(p, v, m) __atomic_store_n((p), (v), (m))
#define atomic_exchange_explicit(p, v, m) __atomic_exchange_n((p), (v), (m))
#define atomic_compare_exchange_strong_explicit(p, e, v, s, f) __atomic_compare_exchange_n((p), (e), (v), 0, (s), (f))
#define atomic_compare_exchange_weak_explicit(p, e, v, s, f) __atomic_compare_exchange_n((p), (e), (v), 1, (s), (f))
#define atomic_fetch_add_explicit(p, v, m) __atomic_c_fetch_add((p), (v), (m))
#define atomic_fetch_sub_explicit(p, v, m) __atomic_c_fetch_sub((p), (v), (m))
#define atomic_fetch_and_explicit(p, v, m) __atomic_fetch_and((p), (v), (m))
#define atomic_fetch_or_explicit(p, v, m) __atomic_fetch_or((p), (v), (m))
#define atomic_fetch_xor_explicit(p, v, m) __atomic_fetch_xor((p), (v), (m))
#define atomic_flag_test_and_set_explicit(p, m) __atomic_exchange_n((p), 1, (m))
#define atomic_flag_clear_explicit(p, m) __atomic_store_n((p), 0, (m))

#define atomic_load(p) atomic_load_explicit((p), memory_order_seq_cst)
#define atomic_store(p, v) atomic_store_explicit((p), (v), memory_order_seq_cst)
#define atomic_exchange(p, v) atomic_exchange_explicit((p), (v), memory_order_seq_cst)
#define atomic_compare_exchange_strong(p, e, v) atomic_compare_exchange_strong_explicit((p), (e), (v), memory_order_seq_cst, memory_order_seq_cst)
#define atomic_compare_exchange_weak(p, e, v) atomic_compare_exchange_weak_explicit((p), (e), (v), memory_order_seq_cst, memory_order_seq_cst)
#define atomic_fetch_add(p, v) atomic_fetch_add_explicit((p), (v), memory_order_seq_cst)
#define atomic_fetch_sub(p, v) atomic_fetch_sub_explicit((p), (v), memory_order_seq_cst)
#define atomic_fetch_and(p, v) atomic_fetch_and_explicit((p), (v), memory_order_seq_cst)
#define atomic_fetch_or(p, v) atomic_fetch_or_explicit((p), (v), memory_order_seq_cst)
#define atomic_fetch_xor(p, v) atomic_fetch_xor_explicit((p), (v), memory_order_seq_cst)
#define atomic_flag_test_and_set(p) atomic_flag_test_and_set_explicit((p), memory_order_seq_cst)
#define atomic_flag_clear(p) atomic_flag_clear_explicit((p), memory_order_seq_cst)
#define atomic_thread_fence(m) __atomic_thread_fence(m)
#define atomic_signal_fence(m) __atomic_signal_fence(m)

#endif
