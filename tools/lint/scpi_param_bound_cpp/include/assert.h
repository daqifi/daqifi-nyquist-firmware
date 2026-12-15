/* #1456: stand-in for XC32's <assert.h>; see _xc32_stub.h. No include guard, as
 * in musl's: C redefines assert at EVERY include, by NDEBUG at that point. The
 * operand is EVALUATED unless NDEBUG, so a read in it counts. */
#include "_xc32_stub.h"
#undef assert
#ifdef NDEBUG
#define assert(x) ((void)0)
#else
#define assert(x) ((void)((x) || (__assert_fail(#x, __FILE__, __LINE__, __func__), 0)))
#endif
#undef static_assert
#define static_assert _Static_assert
