/* Host stand-in for the device header ff.h includes (#1532 test only).
 *
 * ff.c's f_printf assigns one va_list to another. That is valid where va_list
 * is a pointer (the target) and not on x86-64, where it is an array. Wrapped
 * in a struct it compiles; nothing in the test calls f_printf. */
#ifndef STUB_DEVICE_H_1532
#define STUB_DEVICE_H_1532
#include <stdarg.h>
typedef struct { va_list ap; } stub1532_va;
#undef va_start
#undef va_arg
#undef va_end
#define va_list        stub1532_va
#define va_start(a, b) __builtin_va_start((a).ap, b)
#define va_arg(a, t)   __builtin_va_arg((a).ap, t)
#define va_end(a)      __builtin_va_end((a).ap)
#endif
