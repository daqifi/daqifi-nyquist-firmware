/* Host stub: whether a buffer is in cacheable KSEG0 is set by the test, so it
 * can steer disk_write onto its aligned-copy or its direct path. */
#ifndef STUB_SYS_KMEM_H
#define STUB_SYS_KMEM_H
#include <stdbool.h>
extern bool g_stub_is_kva0;
#define IS_KVA0(p) (g_stub_is_kva0)
#endif
