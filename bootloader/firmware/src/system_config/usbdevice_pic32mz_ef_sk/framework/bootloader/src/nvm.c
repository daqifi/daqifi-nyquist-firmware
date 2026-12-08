/*******************************************************************************
  MPLAB Harmony Bootloader Source File
  
  Company:
    Microchip Technology Inc.
  
  File Name:
    nvm.c

  Summary:
    This file contains the source code for handling NVM controllers.

  Description:
    This file contains the source code for the NVM handling functions for PIC32MX
	and MZ devices.
 *******************************************************************************/

// DOM-IGNORE-BEGIN
/*******************************************************************************
Copyright (c) 2013-2014 released Microchip Technology Inc.  All rights reserved.

Microchip licenses to you the right to use, modify, copy and distribute
Software only when embedded on a Microchip microcontroller or digital signal
controller that is integrated into your product or third party product
(pursuant to the sublicense terms in the accompanying license agreement).

You should refer to the license agreement accompanying this Software for
additional information regarding your rights and obligations.

SOFTWARE AND DOCUMENTATION ARE PROVIDED "AS IS" WITHOUT WARRANTY OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING WITHOUT LIMITATION, ANY WARRANTY OF
MERCHANTABILITY, TITLE, NON-INFRINGEMENT AND FITNESS FOR A PARTICULAR PURPOSE.
IN NO EVENT SHALL MICROCHIP OR ITS LICENSORS BE LIABLE OR OBLIGATED UNDER
CONTRACT, NEGLIGENCE, STRICT LIABILITY, CONTRIBUTION, BREACH OF WARRANTY, OR
OTHER LEGAL EQUITABLE THEORY ANY DIRECT OR INDIRECT DAMAGES OR EXPENSES
INCLUDING BUT NOT LIMITED TO ANY INCIDENTAL, SPECIAL, INDIRECT, PUNITIVE OR
CONSEQUENTIAL DAMAGES, LOST PROFITS OR LOST DATA, COST OF PROCUREMENT OF
SUBSTITUTE GOODS, TECHNOLOGY, SERVICES, OR ANY CLAIMS BY THIRD PARTIES
(INCLUDING BUT NOT LIMITED TO ANY DEFENSE THEREOF), OR OTHER SIMILAR COSTS.
 *******************************************************************************/
// DOM-IGNORE-END

#include "nvm.h"
#include "system_config.h"
#include "peripheral/nvm/plib_nvm.h"
#include "system/devcon/sys_devcon.h"
#include "peripheral/int/plib_int.h"
#include <sys/kmem.h>
#include <stdbool.h>
#include <string.h>

typedef struct
{
    uint8_t RecDataLen;
    uint32_t Address;
    uint8_t RecType;
    uint8_t* Data;
    uint8_t CheckSum;
    uint32_t ExtSegAddress;
    uint32_t ExtLinAddress;
}T_HEX_RECORD;

/* Last-written application validity.
 *
 * The bootloader decides "is there an application?" from ONE word: app.c
 * enters the application unless *(uint32_t *)APP_RESET_ADDRESS reads
 * 0xFFFFFFFF. Every host sends the image in file order, and in an XC32 image
 * the record covering APP_RESET_ADDRESS is the first data record. So an
 * update cut off by a power loss or a reset at ANY point after that record
 * left an image whose reset word was programmed and whose remainder was
 * blank, and the next boot jumped into it.
 *
 * So the quad-word at APP_RESET_ADDRESS (16 bytes, 0x9D000000-0x9D00000F) is
 * not programmed when its record arrives. It is captured here and programmed
 * once, as one quad-word operation, when the image's END_OF_FILE record
 * arrives (APP_ProgramHexRecord), and at no other time. Until that single
 * operation completes, the reset word stays erased and the board stays in
 * the bootloader. EOF and not READ_CRC: every host sends EOF as its last
 * PROGRAM_FLASH and before any READ_CRC; some hosts never send READ_CRC at
 * all. A READ_CRC before EOF reads the captured bytes in place of the
 * unprogrammed quad-word (APP_ReadFlashCrc), so a host that verifies before
 * EOF gets the CRC of the image it sent.
 *
 * Not JMP_TO_APP: a host that crashed mid-load leaves the capture pending in
 * RAM while the board stays powered, and the next host's first command can be
 * a JMP_TO_APP (a library's soft-reset recovery, or a "reset bootloader"
 * action, sent before any erase). Programming the capture then would boot the
 * partial image. A host that never sends EOF therefore leaves the board in
 * the bootloader, and an update that does send it recovers.
 *
 * One quad-word write rather than four word writes: this build runs with
 * FECCCON = OFF_UNLOCKED (system_init.c), where both are legal, but with ECC
 * enabled a quad-word may only be programmed as a unit (FRM DS60001193B
 * section 52.6, Table 52-2), and one operation is the smallest window either
 * way.
 *
 * Disabled in a BOOTLOADER_LIVE_UPDATE_STATE_SAVE build, which writes the
 * image into the other panel, where this word is not the boot predicate. */
#if !defined(BOOTLOADER_LIVE_UPDATE_STATE_SAVE)
#define DEFER_RESET_QUAD 1
#else
#define DEFER_RESET_QUAD 0
#endif

#define RESET_QUAD_BYTES 16u

void APP_NVMQuadWordWrite(void* address, uint32_t* data);   /* defined below */

#if DEFER_RESET_QUAD
typedef enum
{
    RESET_QUAD_NONE = 0,    /* nothing captured since ERASE_FLASH */
    RESET_QUAD_PENDING,     /* captured, not yet programmed */
    RESET_QUAD_COMMITTED,   /* programmed and verified; the shadow is kept */
    RESET_QUAD_FAILED       /* programming it failed: stays so until ERASE_FLASH */
} RESET_QUAD_STATE;

static uint32_t deferredResetQuad[RESET_QUAD_BYTES / 4u];
static RESET_QUAD_STATE deferredResetState = RESET_QUAD_NONE;

static void DeferredResetQuad_Clear(void)
{
    memset(deferredResetQuad, 0xFF, sizeof(deferredResetQuad));
    deferredResetState = RESET_QUAD_NONE;
}

/* Merge one word into the shadow the way flash would merge a second program
 * of the same word: programming only clears bits. After a failed flush the
 * load can no longer succeed, so a record re-sent then is dropped here (still
 * not programmed) and the failure stands. After a successful one the shadow
 * holds what was programmed, and a re-sent record (a host retrying a frame
 * whose ACK it lost) merges into it: the next flush then only has to confirm
 * that flash still matches. */
static void DeferredResetQuad_Merge(uint32_t index, uint32_t word)
{
    if (deferredResetState == RESET_QUAD_FAILED)
    {
        return;
    }
    if (deferredResetState == RESET_QUAD_NONE)
    {
        memset(deferredResetQuad, 0xFF, sizeof(deferredResetQuad));
        deferredResetState = RESET_QUAD_PENDING;
    }
    deferredResetQuad[index] &= word;
}

/* Does the reset quad-word in flash equal the shadow? Read uncached, as
 * READ_CRC reads flash (datastream.c). */
static bool DeferredResetQuad_MatchesFlash(void)
{
    volatile const uint32_t *flash =
        (volatile const uint32_t *)PA_TO_KVA1(KVA_TO_PA((uint32_t)APP_RESET_ADDRESS));
    uint32_t i;

    for (i = 0; i < RESET_QUAD_BYTES / 4u; i++)
    {
        if (flash[i] != deferredResetQuad[i])
        {
            return false;
        }
    }
    return true;
}

static void HexRecord_Advance(T_HEX_RECORD *rec, uint32_t n)
{
    rec->Address += n;
    rec->Data += n;
    rec->RecDataLen = (rec->RecDataLen > n) ? (uint8_t)(rec->RecDataLen - n) : 0;
}

/* If the next chunk of `rec` (the same 16- or 4-byte chunk the write path
 * below would program at `ProgAddress`) falls in the reset quad-word, capture
 * it, advance `rec` past it exactly as the write path would, and return true:
 * the caller then skips the write. Otherwise touch nothing and return false. */
static bool DeferredResetQuad_Capture(void *ProgAddress, T_HEX_RECORD *rec)
{
    uint32_t addr = (uint32_t)ProgAddress;
    uint32_t base = (uint32_t)APP_RESET_ADDRESS;
    uint32_t i;

    if (addr < base || addr >= base + RESET_QUAD_BYTES)
    {
        return false;
    }
#if (USE_QUAD_WORD_WRITE)
    /* Same test as the quad-word branch in APP_ProgramHexRecord. */
    if (PLIB_NVM_ExistsProvideQuadData(NVM_ID_0) && (rec->RecDataLen >= 16) &&
            (0 == (addr & 0xF)))
    {
        uint32_t quad[RESET_QUAD_BYTES / 4u];
        memcpy(quad, rec->Data, sizeof(quad));
        for (i = 0; i < RESET_QUAD_BYTES / 4u; i++)
        {
            DeferredResetQuad_Merge(i, quad[i]);
        }
        HexRecord_Advance(rec, 16);
        return true;
    }
#endif
    {
        /* Same word the word branch would build, 0xFF-padded when short. */
        uint32_t word = 0xFFFFFFFF;
        memcpy(&word, rec->Data, (rec->RecDataLen < 4) ? rec->RecDataLen : 4);
        DeferredResetQuad_Merge((addr - base) >> 2, word);
        HexRecord_Advance(rec, 4);
        return true;
    }
}
#endif /* DEFER_RESET_QUAD */

/* Program the captured reset quad-word, if any, as one quad-word operation,
 * and read it back. -> HEX_REC_NORMAL, or HEX_REC_PGM_ERROR if the operation
 * failed or the read-back differs.
 *
 * A failure is STICKY until ERASE_FLASH: a failed program leaves the
 * quad-word in an unknown state and programming it again without an erase is
 * not allowed, so this load cannot succeed any more. Every later call -- a
 * re-sent END_OF_FILE -- returns HEX_REC_PGM_ERROR without touching flash, so
 * a host never gets an ACK for an image whose reset quad-word did not land.
 *
 * A success keeps the shadow (COMMITTED) and never programs the quad-word
 * again: a later call -- a re-sent final frame -- only compares
 * flash with the shadow, which re-sent records of the same image leave
 * unchanged. A re-sent record that would change it cannot be programmed
 * without an erase, so it fails the same way. */
static char APP_FlushDeferredResetVector(void)
{
#if DEFER_RESET_QUAD
    uint32_t quad[RESET_QUAD_BYTES / 4u];

    switch (deferredResetState)
    {
    case RESET_QUAD_NONE:
        return HEX_REC_NORMAL;
    case RESET_QUAD_COMMITTED:
        if (DeferredResetQuad_MatchesFlash())
        {
            return HEX_REC_NORMAL;
        }
        deferredResetState = RESET_QUAD_FAILED;
        return HEX_REC_PGM_ERROR;
    case RESET_QUAD_PENDING:
        break;
    default:    /* RESET_QUAD_FAILED */
        return HEX_REC_PGM_ERROR;
    }

    /* Failed until the read-back below proves otherwise. */
    deferredResetState = RESET_QUAD_FAILED;
    memcpy(quad, deferredResetQuad, sizeof(quad));
    APP_NVMQuadWordWrite((void *)APP_RESET_ADDRESS, quad);
    while (!PLIB_NVM_FlashWriteCycleHasCompleted(NVM_ID_0));
    if (PLIB_NVM_WriteOperationHasTerminated(NVM_ID_0))
    {
        APP_NVMClearError();
        return HEX_REC_PGM_ERROR;
    }
    if (!DeferredResetQuad_MatchesFlash())
    {
        return HEX_REC_PGM_ERROR;
    }
    deferredResetState = RESET_QUAD_COMMITTED;
#endif
    return HEX_REC_NORMAL;
}

/* READ_CRC: the CRC of `length` bytes from `address`, read uncached as
 * READ_CRC always read them. While the reset quad-word is captured but not
 * yet programmed, its bytes are taken from the capture, so the CRC is the one
 * the image will have, and the one READ_CRC returned before the quad-word was
 * deferred. Nothing is programmed here: a host may verify part of the
 * quad-word before the rest of it has arrived, and programming it early
 * would leave the rest unprogrammable without an erase. Once the quad-word
 * is programmed (or failed), flash is read as it is, so a failed program
 * shows up as a CRC mismatch. */
uint16_t APP_ReadFlashCrc(uint32_t address, uint32_t length)
{
    const uint8_t *flash = (const uint8_t *)KVA0_TO_KVA1(address);
#if DEFER_RESET_QUAD
    if (deferredResetState == RESET_QUAD_PENDING)
    {
        /* Differences, not end addresses: address + length can wrap. */
        const uint32_t start = KVA_TO_PA(address);
        const uint32_t quad = KVA_TO_PA((uint32_t)APP_RESET_ADDRESS);
        const uint32_t before = (start < quad) ? (quad - start) : 0u;
        const uint32_t offset = (start < quad) ? 0u : (start - quad);

        if ((before < length) && (offset < RESET_QUAD_BYTES))
        {
            uint32_t n = RESET_QUAD_BYTES - offset;
            uint16_t crc;

            if (n > length - before)
            {
                n = length - before;
            }
            crc = APP_CalculateCrcFrom(0, flash, before);
            crc = APP_CalculateCrcFrom(crc, (const uint8_t *)deferredResetQuad + offset, n);
            return APP_CalculateCrcFrom(crc, flash + before + n, length - before - n);
        }
    }
#endif
    return APP_CalculateCrcFrom(0, flash, length);
}

void APP_NVMOperation(uint32_t nvmop)
{
    
    uint32_t processorStatus;
    
    processorStatus = PLIB_INT_GetStateAndDisable( INT_ID_0 );
    
    // Disable flash write/erase operations
    PLIB_NVM_MemoryModifyInhibit(NVM_ID_0);

    PLIB_NVM_MemoryOperationSelect(NVM_ID_0, nvmop);

    // Allow memory modifications
    PLIB_NVM_MemoryModifyEnable(NVM_ID_0);

    /* Unlock the Flash */
    PLIB_NVM_FlashWriteKeySequence(NVM_ID_0, 0);
    PLIB_NVM_FlashWriteKeySequence(NVM_ID_0, NVM_PROGRAM_UNLOCK_KEY1);
    PLIB_NVM_FlashWriteKeySequence(NVM_ID_0, NVM_PROGRAM_UNLOCK_KEY2);

    PLIB_NVM_FlashWriteStart(NVM_ID_0);
    
    while (!PLIB_NVM_FlashWriteCycleHasCompleted(NVM_ID_0));
    
    PLIB_INT_SetState(INT_ID_0, processorStatus);

}

bool _BTL_IsPageBlank(unsigned int address)
{
    unsigned int *addr = (unsigned int *)(address & (~NVM_PAGE_SIZE + 1));
    unsigned int *endaddr = (unsigned int *)((unsigned int)addr + NVM_PAGE_SIZE);
    bool result = true;
    
    while (result && (addr < endaddr))
    {
        result = 0xFFFFFFFF == *addr;
        addr++;
    }
    
    return result;
}

void APP_FlashErase( void )
{
#if DEFER_RESET_QUAD
    /* A new load starts here: forget a reset quad-word captured by an earlier
     * one that never reached END_OF_FILE. */
    DeferredResetQuad_Clear();
#endif
#if (USE_PAGE_ERASE)
    unsigned int flashAddr = APP_FLASH_BASE_ADDRESS;

    while (flashAddr < APP_FLASH_END_ADDRESS)
    {
        if (!_BTL_IsPageBlank(flashAddr))
        {
            PLIB_NVM_FlashAddressToModify(NVM_ID_0, KVA_TO_PA(flashAddr));
            APP_NVMOperation(PAGE_ERASE_OPERATION);
        }
        flashAddr += NVM_PAGE_SIZE;
    }
#else
    #if defined(BOOTLOADER_LIVE_UPDATE_STATE_SAVE)
    APP_NVMOperation(UPPER_FLASH_REGION_ERASE_OPERATION);
    #else
    /* #909: erase ONLY the lower program-flash panel, never the whole PFM.
     *
     * This used to be FLASH_ERASE_OPERATION (NVMOP = 0b0111, "erase all of
     * program Flash memory"). That wiped 0x1D000000-0x1D1FFFFF, and the
     * application keeps its four 16 KB NVM settings pages -- TopLevel, WiFi
     * credentials, factory ADC calibration and user ADC calibration -- at
     * 0x9D1E0000-0x9D1EFFFF (firmware/src/services/daqifi_settings.h:
     * RESERVED_SETTINGS_ADDR = KSEG0_PROGRAM_MEM_BASE_END - 128 KB). So every
     * in-app customer update destroyed the device's settings and calibration;
     * that is the root cause of #908 and of the "my WiFi credentials /
     * precision reset after updating" reports.
     *
     * NVMOP = 0b0101 erases only the LOWER mapped region of program Flash,
     * 0x1D000000-0x1D0FFFFF on this 2 MB part, leaving the upper region --
     * and therefore the settings pages -- untouched.
     * [X] FRM DS60001193B "Flash Memory with Support for Live Update",
     *     Register 52-1 (NVMCON) bits 3-0:
     *       0111 = "erase all of program Flash memory"
     *       0110 = "erases only the upper mapped region of program Flash"
     *       0101 = "erases only the lower mapped region of program Flash"
     *     and Figure 52-3, which gives the 2 MB geometry: lower mapped region
     *     0x1D000000-0x1D0FFFFF, upper mapped region 0x1D100000-0x1D1FFFFF.
     *
     * Three preconditions, all satisfied here:
     *
     *  1. Execution location. DS60001193B section 52.11.2: "When erasing the
     *     entire PFM area, code must be executing from BFM. When erasing a
     *     single upper or lower PFM bank, code must either be executing from
     *     BFM or from the PFM bank that is not being erased." This bootloader
     *     links entirely into boot flash (btl_mz.ld puts kseg1_boot_mem at
     *     0xBFC00000 and its kseg0_program_mem at 0x9FC01000; the shipped
     *     usb_bootloader.X.production.hex occupies only 0x1FC00000-0x1FC0FFF3
     *     and nothing in PFM), so it runs from BFM and satisfies the stricter
     *     whole-PFM rule as well. The panel erase cannot erase the bootloader.
     *
     *  2. Write protection. The same section: a region erase "will only
     *     succeed if no pages are write-protected in the bank being erased",
     *     which is strictly WEAKER than the whole-PFM erase's "PFM write
     *     protection must be completely disabled". NVMPWP is 0 out of reset
     *     and neither image ever writes it, so nothing changes here.
     *
     *  3. The application must fit in the lower panel. It does, with room to
     *     spare -- but do not trust the figure in this comment, trust the
     *     gate. For scale only: a STANDALONE build of main measured 2026-09-08
     *     reported Total kseg0_program_mem used = 0xB8BBC (756,668 B), 72% of
     *     the 1 MB panel. A bootloader-linked build differs slightly (it
     *     starts 0x480 higher), and any figure written down here goes stale
     *     the moment someone adds a feature. So this is ENFORCED rather than
     *     asserted: tools/release/cut_release.sh measures the ACTUAL release
     *     build and fails the release if its .map's kseg0_program_mem usage
     *     reaches 0x100000, or if any record in the release hex lands at or
     *     above 0x1D100000.
     *
     * Panel swapping does not change any of this. The erase targets the
     * MAPPED region, i.e. the address range above, whichever physical bank
     * NVMCON.PFSWAP has mapped there; and in any case nothing in either image
     * ever writes PFSWAP (NVM_ProgramFlashSwapBank is never called), so it
     * stays at its power-on default.
     *
     * Regression test: test_909_nvm_survives_inapp_update.py in
     * daqifi-python-test-suite drives a real update over
     * FirmwareUpdateService and asserts precision, both calibration
     * coefficients and the WiFi credentials survive it, with firmware_crc32
     * required to CHANGE so a no-op update cannot pass. It reflashes the
     * board, so it is excluded from the release gate and run deliberately.
     *
     * Deliberately NOT using the USE_PAGE_ERASE path as the fix: that loop is
     * O(pages) with a blank check per page, and #532 was a bootloader
     * watchdog/USB-servicing timeout during programming. The panel erase keeps
     * this a single bulk operation and so does not reopen that risk. Page
     * erase remains the documented fallback if the panel erase ever proves
     * wrong on silicon.
     */
    APP_NVMOperation(LOWER_FLASH_REGION_ERASE_OPERATION);
    #endif
#endif
}

void APP_NVMWordWrite(void* address, uint32_t data)
{
     unsigned int addr = KVA_TO_PA((unsigned int) address);
#if defined(BOOTLOADER_LIVE_UPDATE_STATE_SAVE)
    // Ensure we write to the other program flash
    if (addr < 0x1FC00000)
    {
         addr += 0x100000;
    }
#endif
    PLIB_NVM_FlashAddressToModify(NVM_ID_0, addr);

    PLIB_NVM_FlashProvideData(NVM_ID_0, data);

    APP_NVMOperation(WORD_PROGRAM_OPERATION);
}

void APP_NVMRowWrite(void* address, void* data)
{
    unsigned int addr = KVA_TO_PA((unsigned int) address);
    #if defined(BOOTLOADER_LIVE_UPDATE_STATE_SAVE)
    // Ensure we write to the other program flash    
    if (addr < 0x1FC00000)
    {
        addr += 0x100000;
    }
    #endif

    PLIB_NVM_FlashAddressToModify(NVM_ID_0, addr);

    PLIB_NVM_DataBlockSourceAddress(NVM_ID_0, KVA_TO_PA((unsigned int)data));

    APP_NVMOperation(ROW_PROGRAM_OPERATION);
}

void APP_NVMQuadWordWrite(void* address, uint32_t* data)
{
 #if (USE_QUAD_WORD_WRITE)
    unsigned int addr = KVA_TO_PA((unsigned int) address);

    #if defined(BOOTLOADER_LIVE_UPDATE_STATE_SAVE)
    // Ensure we write to the other program flash
    if (addr < 0x1FC00000)
    {
        addr += 0x100000;
    }
    #endif

    if (PLIB_NVM_ExistsProvideQuadData(NVM_ID_0))
    {
        PLIB_NVM_FlashAddressToModify(NVM_ID_0, addr);

        PLIB_NVM_FlashProvideQuadData(NVM_ID_0, data);

        APP_NVMOperation(QUAD_WORD_PROGRAM_OPERATION);
    }
#endif
}

void APP_NVMClearError(void)
{
    APP_NVMOperation(NO_OPERATION);
}

char APP_ProgramHexRecord(uint8_t* HexRecord, int32_t totalLen)
{
    static T_HEX_RECORD HexRecordSt;
    uint8_t Checksum = 0;
    uint32_t i;
    uint32_t WrData;

#if (USE_QUAD_WORD_WRITE)
    uint32_t QuadData[4];   /* For Quad-write operations */
#endif
    void* ProgAddress;
    uint32_t nextRecStartPt = 0;

    while(totalLen>=5) // A hex record must be atleast 5 bytes. (1 Data Len byte + 1 rec type byte+ 2 address bytes + 1 crc)
    {
        HexRecord = &HexRecord[nextRecStartPt];
        HexRecordSt.RecDataLen = HexRecord[0];
        HexRecordSt.RecType = HexRecord[3];
        HexRecordSt.Data = &HexRecord[4];

        //Determine next record starting point.
        nextRecStartPt = HexRecordSt.RecDataLen + 5;

        // Decrement total hex record length by length of current record.
        totalLen = totalLen - nextRecStartPt;

        // Hex Record checksum check.
        Checksum = 0;
        for(i = 0; i < HexRecordSt.RecDataLen + 5; i++)
        {
            Checksum += HexRecord[i];
        }

        if(Checksum != 0)
        {
            return HEX_REC_CRC_ERROR;
        }
        else
        {
            // Hex record checksum OK.
            switch(HexRecordSt.RecType)
            {
                case DATA_RECORD:  //Record Type 00, data record.
                    HexRecordSt.Address = (HexRecord[1]<<8) + HexRecord[2];

                    // Derive the address.
                    HexRecordSt.Address = HexRecordSt.Address + HexRecordSt.ExtLinAddress + HexRecordSt.ExtSegAddress;

                    while(HexRecordSt.RecDataLen) // Loop till all bytes are done.
                    {
                        // Convert the Physical address to Virtual address.
                        ProgAddress = PA_TO_KVA0(HexRecordSt.Address);

                        // Make sure we are not writing boot area and device configuration bits.
                        if(((ProgAddress >= (void *)APP_FLASH_BASE_ADDRESS) && (ProgAddress <= (void *)APP_FLASH_END_ADDRESS)))
                        {
#if DEFER_RESET_QUAD
                            /* The reset quad-word is programmed last, at
                             * END_OF_FILE (see DeferredResetQuad_Capture). */
                            if (DeferredResetQuad_Capture(ProgAddress, &HexRecordSt))
                            {
                                continue;
                            }
#endif
#if (USE_QUAD_WORD_WRITE)
                            /* Determine if we can do this with a quad-word write */
                            if (PLIB_NVM_ExistsProvideQuadData(NVM_ID_0) &&
                                    (HexRecordSt.RecDataLen >= 16) &&
                                    (0 == ((unsigned int)ProgAddress & 0xF)))
                            {
                                memcpy(QuadData, HexRecordSt.Data, 16); // Copy 4 words of data in.
                                APP_NVMQuadWordWrite(ProgAddress, QuadData);
                                // Increment the address.
                                HexRecordSt.Address += 16;
                                // Increment the data pointer.
                                HexRecordSt.Data += 16;
                                // Decrement data len.
                                if(HexRecordSt.RecDataLen > 15)
                                {
                                    HexRecordSt.RecDataLen -= 16;
                                }
                                else
                                {
                                    HexRecordSt.RecDataLen = 0;
                                }
                            }
                            else
#endif
                            {
                                if(HexRecordSt.RecDataLen < 4)
                                {
                                    // Sometimes record data length will not be in multiples of 4. Appending 0xFF will make sure that..
                                    // we don't write junk data in such cases.
                                    WrData = 0xFFFFFFFF;
                                    memcpy(&WrData, HexRecordSt.Data, HexRecordSt.RecDataLen);
                                }
                                else
                                {
                                    memcpy(&WrData, HexRecordSt.Data, 4);
                                }
                                // Write the data into flash.
                                APP_NVMWordWrite(ProgAddress, WrData);
                                // Increment the address.
                                HexRecordSt.Address += 4;
                                // Increment the data pointer.
                                HexRecordSt.Data += 4;
                                // Decrement data len.
                                if(HexRecordSt.RecDataLen > 3)
                                {
                                    HexRecordSt.RecDataLen -= 4;
                                }
                                else
                                {
                                    HexRecordSt.RecDataLen = 0;
                                }
                            }
                            while (!PLIB_NVM_FlashWriteCycleHasCompleted(NVM_ID_0));
                            if (PLIB_NVM_WriteOperationHasTerminated(NVM_ID_0))
                            {                                
                                APP_NVMClearError();
                                return HEX_REC_PGM_ERROR;
                            }
                                // Assert on error. This must be caught during debug phase.
    //                            ASSERT(Result==0);
                        }
                        else if((ProgAddress > (void *)APP_FLASH_END_ADDRESS) && (ProgAddress <= (void *)APP_FLASH_PFM_END_ADDRESS))
                        {
                            /* #1141: this address is still application code
                             * space (the upper panel #909 stopped erasing),
                             * not a boot-area/config-word address -- those
                             * are outside APP_FLASH_PFM_END_ADDRESS entirely
                             * and take the skip branch below unchanged.
                             * Writing here would program flash
                             * that was never erased and silently corrupt the
                             * image while PROGRAM_FLASH still ACKs, so fail
                             * the record instead of dropping it: no ACK is
                             * sent for this command (datastream.c's
                             * PROGRAM_FLASH case only advances to
                             * BOOTLOADER_SEND_RESPONSE on HEX_REC_NORMAL), so
                             * the host sees a failure instead of believing an
                             * incomplete image flashed cleanly. No NVM
                             * operation was attempted for this chunk, so
                             * there is no controller error state to clear
                             * (unlike the PLIB_NVM_WriteOperationHasTerminated
                             * case above). */
                            return HEX_REC_PGM_ERROR;
                        }
                        else    // Out of boundaries (boot area / device configuration bits). Adjust and move on.
                        {
                            // Increment the address.
                            HexRecordSt.Address += 4;
                            // Increment the data pointer.
                            HexRecordSt.Data += 4;
                            // Decrement data len.
                            if(HexRecordSt.RecDataLen > 3)
                            {
                                HexRecordSt.RecDataLen -= 4;
                            }
                            else
                            {
                                HexRecordSt.RecDataLen = 0;
                            }
                        }

                    }
                    break;

                case EXT_SEG_ADRS_RECORD:  // Record Type 02, defines 4th to 19th bits of the data address.
                    HexRecordSt.ExtSegAddress = (HexRecordSt.Data[0]<<12) + (HexRecordSt.Data[1]<<4);
                    
                    // Reset linear address.
                    HexRecordSt.ExtLinAddress = 0;
                    break;

                case EXT_LIN_ADRS_RECORD:   // Record Type 04, defines 16th to 31st bits of the data address.
                    HexRecordSt.ExtLinAddress = (HexRecordSt.Data[0]<<24) + (HexRecordSt.Data[1]<<16);

                    // Reset segment address.
                    HexRecordSt.ExtSegAddress = 0;
                    break;

                case END_OF_FILE_RECORD:  //Record Type 01, defines the end of file record.
                    HexRecordSt.ExtSegAddress = 0;
                    HexRecordSt.ExtLinAddress = 0;
                    /* Every record of the image has been programmed: now,
                     * and only now, program the reset quad-word, which makes
                     * the image bootable. A failure is not ACKed. */
                    if (APP_FlushDeferredResetVector() != HEX_REC_NORMAL)
                    {
                        return HEX_REC_PGM_ERROR;
                    }
                    break;
                default:
                    HexRecordSt.ExtSegAddress = 0;
                    HexRecordSt.ExtLinAddress = 0;
                    break;
            }

        }
    }//while(1)


    if ( (HexRecordSt.RecType == DATA_RECORD) || (HexRecordSt.RecType == EXT_SEG_ADRS_RECORD)
            || (HexRecordSt.RecType == EXT_LIN_ADRS_RECORD) || (HexRecordSt.RecType == END_OF_FILE_RECORD) )
    {
        return HEX_REC_NORMAL;
    }
    else
    {
        return HEX_REC_UNKNOW_TYPE;
    }

}
