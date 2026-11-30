/* xcc: <stddef.h> (C11 7.19). Honors glibc's __need_* requests for single definitions. */
#if !defined(__need_size_t) && !defined(__need_ptrdiff_t) && !defined(__need_wchar_t) \
	&& !defined(__need_NULL) && !defined(__need_wint_t) && !defined(__need_max_align_t)
#define __xcc_stddef_all 1
#endif

#if defined(__xcc_stddef_all) || defined(__need_size_t)
#ifndef __xcc_size_t
#define __xcc_size_t
typedef __SIZE_TYPE__ size_t;
#endif
#endif

#if defined(__xcc_stddef_all) || defined(__need_ptrdiff_t)
#ifndef __xcc_ptrdiff_t
#define __xcc_ptrdiff_t
typedef __PTRDIFF_TYPE__ ptrdiff_t;
#endif
#endif

#if defined(__xcc_stddef_all) || defined(__need_wchar_t)
#ifndef __xcc_wchar_t
#define __xcc_wchar_t
typedef __WCHAR_TYPE__ wchar_t;
#endif
#endif

#if defined(__need_wint_t)
#ifndef __xcc_wint_t
#define __xcc_wint_t
typedef unsigned int wint_t;
#endif
#endif

#if defined(__xcc_stddef_all) || defined(__need_NULL)
#undef NULL
#define NULL ((void *)0)
#endif

#if defined(__xcc_stddef_all) || defined(__need_max_align_t)
#ifndef __xcc_max_align_t
#define __xcc_max_align_t
typedef struct {
	long long __ll;
#ifdef __riscv
	_Alignas(16) unsigned char __ld[16];
#else
	long double __ld;
#endif
} max_align_t;
#endif
#endif

#ifdef __xcc_stddef_all
#ifndef offsetof
#define offsetof(type, member) __builtin_offsetof(type, member)
#endif
#undef __xcc_stddef_all
#endif

#undef __need_size_t
#undef __need_ptrdiff_t
#undef __need_wchar_t
#undef __need_NULL
#undef __need_wint_t
#undef __need_max_align_t
