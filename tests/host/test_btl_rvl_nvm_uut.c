/* The REAL bootloader nvm.c, as one host translation unit, for
 * test_btl_reset_vector_last.c. Built with warnings off, like
 * test_1198_datastream_uut.c: vendored Harmony code compiled for a platform it
 * was not written for (it casts pointers to 32-bit integers throughout), and
 * its warnings are not this test's subject. stubs/btl_rvl/ supplies the PLIB
 * and XC32 headers; nvm.h and system_config.h are the bootloader's own.
 *
 * What is NOT the real code: the NVM controller. The PLIB calls below apply
 * each started operation to a fake flash array the way the silicon does for
 * what this test asserts -- programming can only clear bits, an erase sets
 * them -- and log it. */
#include "nvm.c"

#include <stdio.h>
#include <stdlib.h>

#include "test_btl_rvl_uut.h"

#define FAKE_PA_BASE  0x1D000000u
#define FAKE_BYTES    (APP_FLASH_LOWER_PANEL_SIZE + APP_FLASH_UPPER_PANEL_SIZE)
#define MAX_OPS       4096

static uint32_t fakeFlash[FAKE_BYTES / 4u];

static uint32_t selectedOp;
static uint32_t targetPa;
static uint32_t wordData;
static uint32_t quadData[4];
static bool terminated;

static int opCount;
static int opCode[MAX_OPS];
static uint32_t opPa[MAX_OPS];

static bool failArmed;
static uint32_t failPa;
static bool dropArmed;
static uint32_t dropPa;

const int rvl_HEX_NORMAL = HEX_REC_NORMAL;
const int rvl_HEX_PGM_ERROR = HEX_REC_PGM_ERROR;
const uint32_t rvl_RESET_PA = KVA_TO_PA(APP_RESET_ADDRESS);
const uint32_t rvl_FLASH_PA = KVA_TO_PA(APP_FLASH_BASE_ADDRESS);
const int rvl_OP_NONE = NO_OPERATION;
const int rvl_OP_WORD = WORD_PROGRAM_OPERATION;
const int rvl_OP_QUAD = QUAD_WORD_PROGRAM_OPERATION;
const int rvl_OP_LOWER_ERASE = LOWER_FLASH_REGION_ERASE_OPERATION;

static uint32_t *FakeWord(uint32_t pa)
{
    if ((pa < FAKE_PA_BASE) || (pa >= FAKE_PA_BASE + FAKE_BYTES))
    {
        fprintf(stderr, "fake flash: access outside the PFM at PA 0x%08X\n", pa);
        abort();
    }
    return &fakeFlash[(pa - FAKE_PA_BASE) / 4u];
}

uintptr_t rvl_FakeFlashHostAddress(uint32_t pa)
{
    return (uintptr_t)FakeWord(pa);
}

void PLIB_NVM_MemoryModifyInhibit(NVM_MODULE_ID index) { (void)index; }
void PLIB_NVM_MemoryModifyEnable(NVM_MODULE_ID index) { (void)index; }
void PLIB_NVM_FlashWriteKeySequence(NVM_MODULE_ID index, uint32_t key) { (void)index; (void)key; }
bool PLIB_NVM_FlashWriteCycleHasCompleted(NVM_MODULE_ID index) { (void)index; return true; }
bool PLIB_NVM_WriteOperationHasTerminated(NVM_MODULE_ID index) { (void)index; return terminated; }
bool PLIB_NVM_ExistsProvideQuadData(NVM_MODULE_ID index) { (void)index; return true; }
void PLIB_NVM_DataBlockSourceAddress(NVM_MODULE_ID index, uint32_t address) { (void)index; (void)address; }

void PLIB_NVM_MemoryOperationSelect(NVM_MODULE_ID index, uint32_t operation)
{
    (void)index;
    selectedOp = operation;
}

void PLIB_NVM_FlashAddressToModify(NVM_MODULE_ID index, uint32_t address)
{
    (void)index;
    targetPa = address;
}

void PLIB_NVM_FlashProvideData(NVM_MODULE_ID index, uint32_t data)
{
    (void)index;
    wordData = data;
}

void PLIB_NVM_FlashProvideQuadData(NVM_MODULE_ID index, uint32_t *data)
{
    (void)index;
    memcpy(quadData, data, sizeof(quadData));
}

/* Is this program operation to be failed or dropped? Consumes the arming. */
static bool Injected(uint32_t pa, bool *armed, uint32_t armedPa)
{
    if (*armed && (pa == armedPa))
    {
        *armed = false;
        return true;
    }
    return false;
}

void PLIB_NVM_FlashWriteStart(NVM_MODULE_ID index)
{
    uint32_t i;
    (void)index;

    if (opCount < MAX_OPS)
    {
        opCode[opCount] = (int)selectedOp;
        opPa[opCount] = (selectedOp == WORD_PROGRAM_OPERATION ||
                         selectedOp == QUAD_WORD_PROGRAM_OPERATION) ? targetPa : 0u;
        opCount++;
    }

    switch (selectedOp)
    {
    case NO_OPERATION:
        terminated = false;
        break;
    case LOWER_FLASH_REGION_ERASE_OPERATION:
        for (i = 0; i < APP_FLASH_LOWER_PANEL_SIZE / 4u; i++)
        {
            fakeFlash[i] = 0xFFFFFFFFu;
        }
        break;
    case WORD_PROGRAM_OPERATION:
    case QUAD_WORD_PROGRAM_OPERATION:
    {
        const bool quad = (selectedOp == QUAD_WORD_PROGRAM_OPERATION);
        const uint32_t pa = targetPa & (quad ? ~0xFu : ~0x3u);
        if (Injected(targetPa, &failArmed, failPa))
        {
            terminated = true;
            break;
        }
        if (Injected(targetPa, &dropArmed, dropPa))
        {
            break;
        }
        if (quad)
        {
            for (i = 0; i < 4u; i++)
            {
                *FakeWord(pa + 4u * i) &= quadData[i];
            }
        }
        else
        {
            *FakeWord(pa) &= wordData;
        }
        break;
    }
    default:
        fprintf(stderr, "fake flash: unexpected NVM operation %u\n", selectedOp);
        abort();
    }
}

void rvl_Reset(void)
{
    uint32_t i;
    for (i = 0; i < FAKE_BYTES / 4u; i++)
    {
        fakeFlash[i] = 0x13579BDFu;     /* a previous image, not blank */
    }
    opCount = 0;
    terminated = false;
    failArmed = false;
    dropArmed = false;
}

void rvl_Erase(void) { APP_FlashErase(); }

int rvl_Program(const uint8_t *records, int len)
{
    /* APP_ProgramHexRecord takes a mutable pointer and does not write
     * through it; datastream.c hands it the command buffer. */
    static uint8_t buf[512];
    if (len > (int)sizeof(buf))
    {
        abort();
    }
    memcpy(buf, records, (size_t)len);
    return (int)APP_ProgramHexRecord(buf, len);
}

int rvl_Flush(void) { return (int)APP_FlushDeferredResetVector(); }
uint16_t rvl_ReadCrc(uint32_t address, uint32_t length) { return APP_ReadFlashCrc(address, length); }

/* bootloader.c is not host-compilable, so the CRC is a stand-in: any running
 * state over the bytes in order will do, because what is under test is which
 * bytes APP_ReadFlashCrc feeds it, and in what order. */
uint16_t APP_CalculateCrcFrom(uint16_t crc, const uint8_t *data, uint32_t len)
{
    while (len--)
    {
        crc = (uint16_t)(((crc << 3) | (crc >> 13)) ^ *data++ ^ 0x2D);
    }
    return crc;
}

uint16_t rvl_Crc(const uint8_t *data, uint32_t len) { return APP_CalculateCrcFrom(0, data, len); }

uint32_t rvl_Word(uint32_t pa) { return *FakeWord(pa); }

int rvl_OpCount(void) { return opCount; }
int rvl_OpCode(int i) { return opCode[i]; }
uint32_t rvl_OpPa(int i) { return opPa[i]; }

void rvl_FailNextProgramAt(uint32_t pa)
{
    failArmed = true;
    failPa = pa;
}

void rvl_DropNextProgramAt(uint32_t pa)
{
    dropArmed = true;
    dropPa = pa;
}
