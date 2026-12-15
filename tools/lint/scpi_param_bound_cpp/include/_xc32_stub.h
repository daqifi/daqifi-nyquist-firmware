/* #1456: the parse-level stand-in for XC32's system headers (musl, pic32m-libs,
 * xc.h and the PIC32MZ-EF device header), used ONLY by
 * tools/lint/scpi_param_bound_ast.py's host preprocessing in CI.
 *
 * It declares what PARSING the firmware needs and nothing about behaviour:
 * typedef names (a C parser must know them), function-like macros whose
 * arguments are types (va_arg, offsetof), macros that build string literals
 * (PRIu32), and the values the firmware tests in #if. It declares no function:
 * a system macro or function it leaves out is then a call to an undeclared
 * name, and the checker refuses one with a read or a context in its operand
 * (XC32's macro could use that operand twice).
 *
 * It can drift from the real headers. Three things keep that honest:
 *   - every macro here must have XC32's own definition, kept in
 *     ../xc32_macros.txt; each run compares them (copy XC32's text, then
 *     run --regen-predefs);
 *   - a typedef name the stub lacks makes the unit fail to parse, and a unit
 *     that does not parse fails the check (fail-closed);
 *   - `scpi_param_bound_ast.py --xc32` re-runs the analysis on XC32's own
 *     preprocessor output and must give identical per-row bounds; each PR
 *     touching the lint quotes that run.
 * Every type comes from the compiler's own __*_TYPE__ predefines (predefs.h),
 * so the widths are XC32's, not the host's. */
#ifndef XC32_STUB_H
#define XC32_STUB_H

/* ---- stddef / stdint / stdbool / stdarg ---------------------------------- */
typedef __SIZE_TYPE__ size_t;
typedef int ssize_t;
typedef __PTRDIFF_TYPE__ ptrdiff_t;
typedef __WCHAR_TYPE__ wchar_t;
typedef long long max_align_t;
#define NULL ((void *)0)
#define offsetof(type,member) __builtin_offsetof(type, member)

typedef __INT8_TYPE__ int8_t;
typedef __INT16_TYPE__ int16_t;
typedef __INT32_TYPE__ int32_t;
typedef __INT64_TYPE__ int64_t;
typedef __UINT8_TYPE__ uint8_t;
typedef __UINT16_TYPE__ uint16_t;
typedef __UINT32_TYPE__ uint32_t;
typedef __UINT64_TYPE__ uint64_t;
typedef __INT_LEAST8_TYPE__ int_least8_t;
typedef __INT_LEAST16_TYPE__ int_least16_t;
typedef __INT_LEAST32_TYPE__ int_least32_t;
typedef __INT_LEAST64_TYPE__ int_least64_t;
typedef __UINT_LEAST8_TYPE__ uint_least8_t;
typedef __UINT_LEAST16_TYPE__ uint_least16_t;
typedef __UINT_LEAST32_TYPE__ uint_least32_t;
typedef __UINT_LEAST64_TYPE__ uint_least64_t;
typedef __INT_FAST8_TYPE__ int_fast8_t;
typedef __INT_FAST16_TYPE__ int_fast16_t;
typedef __INT_FAST32_TYPE__ int_fast32_t;
typedef __INT_FAST64_TYPE__ int_fast64_t;
typedef __UINT_FAST8_TYPE__ uint_fast8_t;
typedef __UINT_FAST16_TYPE__ uint_fast16_t;
typedef __UINT_FAST32_TYPE__ uint_fast32_t;
typedef __UINT_FAST64_TYPE__ uint_fast64_t;
typedef __INTPTR_TYPE__ intptr_t;
typedef __UINTPTR_TYPE__ uintptr_t;
typedef __INTMAX_TYPE__ intmax_t;
typedef __UINTMAX_TYPE__ uintmax_t;

#define INT8_MIN (-0x7f - 1)
#define INT16_MIN (-0x7fff -1)
#define INT32_MIN (-0x7fffffff -1)
#define INT64_MIN (-0x7fffffffffffffffLL -1)
#define INT8_MAX 0x7f
#define INT16_MAX 0x7fff
#define INT32_MAX 0x7fffffff
#define INT64_MAX 0x7fffffffffffffffLL
#define UINT8_MAX 0xff
#define UINT16_MAX 0xffff
#define UINT32_MAX 0xffffffffU
#define UINT64_MAX 0xffffffffffffffffULL
#define INTPTR_MIN (-0x7fffffff -1)
#define INTPTR_MAX INT32_MAX
#define UINTPTR_MAX 0xffffffffU
#define INTMAX_MAX INT64_MAX
#define UINTMAX_MAX UINT64_MAX
#define SIZE_MAX 0xffffffffU
#define PTRDIFF_MAX INT32_MAX
#define PTRDIFF_MIN (-0x7fffffff -1)
#define INT8_C(c) __INT8_C(c)
#define INT16_C(c) __INT16_C(c)
#define INT32_C(c) __INT32_C(c)
#define INT64_C(c) __INT64_C(c)
#define UINT8_C(c) __UINT8_C(c)
#define UINT16_C(c) __UINT16_C(c)
#define UINT32_C(c) __UINT32_C(c)
#define UINT64_C(c) __UINT64_C(c)

#define bool _Bool
#define true 1
#define false 0
#define __bool_true_false_are_defined 1

typedef __builtin_va_list va_list;
typedef __builtin_va_list __gnuc_va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v) __builtin_va_end(v)
#define va_arg(v, l) __builtin_va_arg(v, l)
#define va_copy(d, s) __builtin_va_copy(d, s)

/* ---- limits / float ------------------------------------------------------ */
#define CHAR_BIT 8
#define SCHAR_MIN (-128)
#define SCHAR_MAX 127
#define UCHAR_MAX 255
#define CHAR_MIN (-128)
#define CHAR_MAX 127
#define SHRT_MIN (-1 - 0x7fff)
#define SHRT_MAX 0x7fff
#define USHRT_MAX 0xffff
#define INT_MIN (-0x7fffffff -1)
#define INT_MAX 0x7fffffff
#define UINT_MAX (2U*0x7fffffff +1)
#define LONG_MIN (-LONG_MAX - 1)
#define LONG_MAX 0x7fffffffL
#define ULONG_MAX (2UL * LONG_MAX + 1)
#define LLONG_MIN (-LLONG_MAX - 1)
#define LLONG_MAX 0x7fffffffffffffffLL
#define ULLONG_MAX (2ULL * LLONG_MAX + 1)
#define FLT_MAX __FLT_MAX__
#define FLT_MIN __FLT_MIN__
#define FLT_EPSILON __FLT_EPSILON__
#define DBL_MAX __DBL_MAX__
#define DBL_MIN __DBL_MIN__
#define DBL_EPSILON __DBL_EPSILON__
#define FLT_DIG __FLT_DIG__
#define DBL_DIG __DBL_DIG__

/* ---- inttypes: format macros build string literals, so they must exist -- */
#define PRId8 "d"
#define PRId16 "d"
#define PRId32 "d"
#define PRId64 "lld"
#define PRIi8 "i"
#define PRIi16 "i"
#define PRIi32 "i"
#define PRIi64 "lli"
#define PRIu8 "u"
#define PRIu16 "u"
#define PRIu32 "u"
#define PRIu64 "llu"
#define PRIo32 "o"
#define PRIx8 "x"
#define PRIx16 "x"
#define PRIx32 "x"
#define PRIx64 "llx"
#define PRIX8 "X"
#define PRIX16 "X"
#define PRIX32 "X"
#define PRIX64 "llX"
#define PRIuPTR "u"
#define PRIxPTR "x"
#define PRIdPTR "d"
#define PRIuMAX "llu"
#define PRIdMAX "lld"
#define SCNu32 "u"
#define SCNd32 "d"
#define SCNx32 "x"

/* ---- stdio / stdlib / string / time / errno / math / ctype --------------- */
typedef struct _IO_FILE FILE;
typedef long long fpos_t;
typedef long long off_t;
typedef long long time_t;
typedef long clock_t;
struct tm { int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday,
            tm_yday, tm_isdst; };
struct timespec { time_t tv_sec; long tv_nsec; };
typedef struct { int quot, rem; } div_t;
typedef struct { long quot, rem; } ldiv_t;
typedef struct { long long quot, rem; } lldiv_t;
#define EOF (-1)
#define BUFSIZ 1024
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define RAND_MAX (0x7fff)
#define CLOCKS_PER_SEC 1000000L
#define EINVAL 22
#define ERANGE 34
#define ENOMEM 12
#define EIO 5
#define HUGE_VAL ((double)__builtin_inff())
#define HUGE_VALF __builtin_inff()
#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
#define M_PI 3.14159265358979323846
#define alloca __builtin_alloca

/* ---- endian ------------------------------------------------------------ */
#define __LITTLE_ENDIAN 1234
#define __BIG_ENDIAN 4321
#define __BYTE_ORDER __LITTLE_ENDIAN
#define LITTLE_ENDIAN __LITTLE_ENDIAN
#define BIG_ENDIAN __BIG_ENDIAN
#define BYTE_ORDER __BYTE_ORDER

/* ---- pic32m-libs / xc.h / the device header ---------------------------- */
/* cp0defs.h: the C-side register numbers (the assembler spelling is `$n, 0`). */
#define _CP0_ERRCTL 26
#define _CP0_TAGLO 28
/* sys/attribs.h: the declaration-position attribute macros. Their arguments are
 * vectors and priorities, never code. */
#define __ISR(v,...) __attribute__((vector(v), interrupt(__VA_ARGS__), nomips16))
#define __ISR_AT_VECTOR(v,...) __attribute__((at_vector(v), interrupt(__VA_ARGS__), nomips16))
#define __ISR_SINGLE() __ISR_SINGLE__
#define __longramfunc__ __attribute__ ((ramfunc,section(".ramfunc"),far, unique_section,noinline))
#define __ramfunc__ __attribute__ ((ramfunc,section(".ramfunc"),unique_section,noinline))
#define __section__(n) __attribute__ ((section (n)))
#define __unique_section__ __attribute__ ((unique_section))
#define __longcall__ __attribute__ ((far))
/* The device header's bitfield structs, as opaque typedefs: the firmware names
 * these two as TYPES, so the parser must know them. A new one fails to parse,
 * which is fail-closed and tells you to add it here. */
typedef struct __DCH0CONbits_s __DCH0CONbits_t;
typedef struct __USBCRCONbits_s __USBCRCONbits_t;

#endif /* XC32_STUB_H */
