/* Host stand-in for the interrupt PLIB calls nvm.c makes. */
#ifndef BTLRVL_STUB_PLIB_INT_H
#define BTLRVL_STUB_PLIB_INT_H
#include <stdint.h>
typedef enum { INT_ID_0 = 0 } INT_MODULE_ID;
static inline uint32_t PLIB_INT_GetStateAndDisable(INT_MODULE_ID index) { (void)index; return 1u; }
static inline void PLIB_INT_SetState(INT_MODULE_ID index, uint32_t state) { (void)index; (void)state; }
#endif
