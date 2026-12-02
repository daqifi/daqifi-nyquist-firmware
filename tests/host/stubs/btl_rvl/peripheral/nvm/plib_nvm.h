/* Host stand-in for the NVM PLIB calls nvm.c makes. The operation codes are
 * opaque here: the UUT only needs to tell them apart. Every function is
 * defined in test_btl_rvl_nvm_uut.c. */
#ifndef BTLRVL_STUB_PLIB_NVM_H
#define BTLRVL_STUB_PLIB_NVM_H
#include <stdbool.h>
#include <stdint.h>
typedef enum { NVM_ID_0 = 0 } NVM_MODULE_ID;
typedef enum
{
    NO_OPERATION = 0,
    WORD_PROGRAM_OPERATION,
    QUAD_WORD_PROGRAM_OPERATION,
    ROW_PROGRAM_OPERATION,
    PAGE_ERASE_OPERATION,
    LOWER_FLASH_REGION_ERASE_OPERATION,
    UPPER_FLASH_REGION_ERASE_OPERATION,
    FLASH_ERASE_OPERATION
} NVM_OPERATION_MODE;
#define NVM_PAGE_SIZE 0x4000u

void PLIB_NVM_MemoryModifyInhibit(NVM_MODULE_ID index);
void PLIB_NVM_MemoryModifyEnable(NVM_MODULE_ID index);
void PLIB_NVM_MemoryOperationSelect(NVM_MODULE_ID index, uint32_t operation);
void PLIB_NVM_FlashWriteKeySequence(NVM_MODULE_ID index, uint32_t key);
void PLIB_NVM_FlashWriteStart(NVM_MODULE_ID index);
bool PLIB_NVM_FlashWriteCycleHasCompleted(NVM_MODULE_ID index);
bool PLIB_NVM_WriteOperationHasTerminated(NVM_MODULE_ID index);
void PLIB_NVM_FlashAddressToModify(NVM_MODULE_ID index, uint32_t address);
void PLIB_NVM_FlashProvideData(NVM_MODULE_ID index, uint32_t data);
bool PLIB_NVM_ExistsProvideQuadData(NVM_MODULE_ID index);
void PLIB_NVM_FlashProvideQuadData(NVM_MODULE_ID index, uint32_t *data);
void PLIB_NVM_DataBlockSourceAddress(NVM_MODULE_ID index, uint32_t address);
#endif
