/* The interface between test_btl_reset_vector_last.c and
 * test_btl_rvl_nvm_uut.c (the REAL bootloader nvm.c, compiled on the host
 * against a fake flash). Only plain C types cross it. Every constant is
 * exported FROM the real headers by the UUT, so none of them is a copy. */
#ifndef TEST_BTL_RVL_UUT_H
#define TEST_BTL_RVL_UUT_H

#include <stdbool.h>
#include <stdint.h>

extern const int rvl_HEX_NORMAL;
extern const int rvl_HEX_PGM_ERROR;
extern const uint32_t rvl_RESET_PA;     /* KVA_TO_PA(APP_RESET_ADDRESS) */
extern const uint32_t rvl_FLASH_PA;     /* KVA_TO_PA(APP_FLASH_BASE_ADDRESS) */

/* Operation codes the fake records in its log. */
extern const int rvl_OP_NONE;           /* NO_OPERATION: nvm.c's error clear */
extern const int rvl_OP_WORD;
extern const int rvl_OP_QUAD;
extern const int rvl_OP_LOWER_ERASE;

/* Fill the fake flash with a non-blank "previous image" pattern, clear the
 * operation log and the fault injectors. Does NOT touch nvm.c's state. */
void rvl_Reset(void);

/* The real entry points. */
void rvl_Erase(void);                               /* APP_FlashErase */
int rvl_Program(const uint8_t *records, int len);   /* APP_ProgramHexRecord */
int rvl_Flush(void);                                /* APP_FlushDeferredResetVector */
uint16_t rvl_ReadCrc(uint32_t address, uint32_t length); /* APP_ReadFlashCrc (READ_CRC) */
uint16_t rvl_Crc(const uint8_t *data, uint32_t len);     /* the stand-in CRC, from 0 */

/* One word of fake flash at a physical address. */
uint32_t rvl_Word(uint32_t pa);

/* The log of NVM operations started, in order. For an erase, pa is 0. */
int rvl_OpCount(void);
int rvl_OpCode(int i);
uint32_t rvl_OpPa(int i);

/* The next program operation at `pa` terminates with an error and writes
 * nothing (WriteOperationHasTerminated reads true until NO_OPERATION). */
void rvl_FailNextProgramAt(uint32_t pa);
/* The next program operation at `pa` reports success and writes nothing. */
void rvl_DropNextProgramAt(uint32_t pa);

#endif
