/* xcc: <stdarg.h> (C11 7.16). `__need___va_list` (glibc) asks for __gnuc_va_list only. */
#ifndef __xcc_gnuc_va_list
#define __xcc_gnuc_va_list
typedef __builtin_va_list __gnuc_va_list;
#endif

#ifdef __need___va_list
#undef __need___va_list
#else
#ifndef __xcc_stdarg_h
#define __xcc_stdarg_h

typedef __builtin_va_list va_list;

#define va_start(ap, param) __builtin_va_start(ap, param)
#define va_arg(ap, type) __builtin_va_arg(ap, type)
#define va_end(ap) __builtin_va_end(ap)
#define va_copy(dst, src) __builtin_va_copy(dst, src)
#define __va_copy(dst, src) __builtin_va_copy(dst, src)

#endif
#endif
