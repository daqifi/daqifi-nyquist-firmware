/* Host stand-in for XC32's <sys/kmem.h>, for test_btl_reset_vector_last (see
 * ../README.md). */
#ifndef BTLRVL_STUB_SYS_KMEM_H
#define BTLRVL_STUB_SYS_KMEM_H
#include <stdint.h>
/* Defined by the UUT: a host pointer to the fake flash word at physical `pa`. */
uintptr_t rvl_FakeFlashHostAddress(uint32_t pa);
#define KVA_TO_PA(v)    ((uint32_t)(uintptr_t)(v) & 0x1FFFFFFFu)
#define PA_TO_KVA0(pa)  ((void *)(uintptr_t)((uint32_t)(pa) | 0x80000000u))
#define PA_TO_KVA1(pa)  rvl_FakeFlashHostAddress((uint32_t)(pa))
/* Byte-exact: the fake is word-addressed, so add back the byte offset. */
#define KVA0_TO_KVA1(v) (rvl_FakeFlashHostAddress(KVA_TO_PA(v) & ~3u) + (KVA_TO_PA(v) & 3u))
#endif
