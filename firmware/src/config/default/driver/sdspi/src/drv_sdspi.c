/*******************************************************************************
  SD Card (SPI) Driver

  Company:
    Microchip Technology Inc.

  File Name:
    drv_sdspi.c

  Summary:
    SD Card (SPI) Asynchronous driver implementation.

  Description:
    This file contains the SD Card (SPI) Driver's asynchronous driver implementation.
*******************************************************************************/

//DOM-IGNORE-BEGIN
/*******************************************************************************
* Copyright (C) 2019 Microchip Technology Inc. and its subsidiaries.
*
* Subject to your compliance with these terms, you may use Microchip software
* and any derivatives exclusively with Microchip products. It is your
* responsibility to comply with third party license terms applicable to your
* use of third party software (including open source software) that may
* accompany Microchip software.
*
* THIS SOFTWARE IS SUPPLIED BY MICROCHIP "AS IS". NO WARRANTIES, WHETHER
* EXPRESS, IMPLIED OR STATUTORY, APPLY TO THIS SOFTWARE, INCLUDING ANY IMPLIED
* WARRANTIES OF NON-INFRINGEMENT, MERCHANTABILITY, AND FITNESS FOR A
* PARTICULAR PURPOSE.
*
* IN NO EVENT WILL MICROCHIP BE LIABLE FOR ANY INDIRECT, SPECIAL, PUNITIVE,
* INCIDENTAL OR CONSEQUENTIAL LOSS, DAMAGE, COST OR EXPENSE OF ANY KIND
* WHATSOEVER RELATED TO THE SOFTWARE, HOWEVER CAUSED, EVEN IF MICROCHIP HAS
* BEEN ADVISED OF THE POSSIBILITY OR THE DAMAGES ARE FORESEEABLE. TO THE
* FULLEST EXTENT ALLOWED BY LAW, MICROCHIP'S TOTAL LIABILITY ON ALL CLAIMS IN
* ANY WAY RELATED TO THIS SOFTWARE WILL NOT EXCEED THE AMOUNT OF FEES, IF ANY,
* THAT YOU HAVE PAID DIRECTLY TO MICROCHIP FOR THIS SOFTWARE.
 *******************************************************************************/
//DOM-IGNORE-END


// *****************************************************************************
// *****************************************************************************
// Section: Include Files
// *****************************************************************************
// *****************************************************************************
#include <string.h>
#include "drv_sdspi_driver_interface.h"
#include "drv_sdspi_crc.h"
#include "driver/spi/drv_spi.h"

/* DAQiFi patch (#WINC-recovery, 2026-07-02): shared-SPI-bus lock hygiene.
 * See DRV_SDSPI_ReleaseBus, the CHK_FOR_CARD lock rollback, and the
 * command-executor bus-completion watchdog (#567 extension). */
#define LOG_MODULE LOG_MODULE_SD
#define LOG_LVL LOG_LEVEL_SD   /* compile ceiling: without this every LOG_D in this file is a no-op (found #589 P1) */
#include "Util/Logger.h"

#include "drv_sdspi_local.h"
#include "driver/sdspi/src/drv_sdspi_file_system.h"

/* #1337: test seam in DRV_SDSPI_SetupXfer (see there); empty on target. */
#ifndef DRV_SDSPI_TEST_HOOK_SEQ
#define DRV_SDSPI_TEST_HOOK_SEQ(point)
#endif

static bool lDRV_SDSPI_RequestRefused(DRV_SDSPI_OBJ* dObj, const DRV_SDSPI_BUFFER_OBJ* bufObj);

/* MISRA C-2012 Rule 11.3 deviated:5 Deviation record ID -  H3_MISRAC_2012_R_11_3_DR_1 */

// *****************************************************************************
// *****************************************************************************
// Section: File Scope Variables
// *****************************************************************************
// *****************************************************************************
static CACHE_ALIGN uint8_t gDrvSDSPICmdResponseBuffer [DRV_SDSPI_INSTANCES_NUMBER][16] ;
static CACHE_ALIGN uint8_t gDrvSDSPIClkPulseData [DRV_SDSPI_INSTANCES_NUMBER][10];
static CACHE_ALIGN uint8_t gDrvSDSPICsdData [DRV_SDSPI_INSTANCES_NUMBER][20];
static CACHE_ALIGN uint8_t gDrvSDSPICidData [DRV_SDSPI_INSTANCES_NUMBER][20];
static CACHE_ALIGN uint8_t gDrvSDSPITempCidData [DRV_SDSPI_INSTANCES_NUMBER][20];


static DRV_SDSPI_OBJ gDrvSDSPIObj[DRV_SDSPI_INSTANCES_NUMBER];

// *****************************************************************************
/* SD Card command table

  Summary:
    Defines the a command table for SD card.

  Description:
    This data structure makes a command table for the SD Card with the command,
    its CRC, expected response and a flag indicating whether the driver expects
    more data or not. This makes the SD card commands easier to handle.

  Remarks:
    The actual response for the command 'CMD_SD_SEND_OP_COND'is R3, but it has
    same number of bytes as R7. So R7 is used in the table.
*/

static const DRV_SDSPI_CMD_OBJ gDrvSDSPICmdTable[] =
{
    /* Command                            response     response length*/
    {CMD_VALUE_GO_IDLE_STATE,             RESPONSE_R1,  1 },
    {CMD_VALUE_SEND_OP_COND,              RESPONSE_R1,  1 },
    {CMD_VALUE_SEND_IF_COND,              RESPONSE_R7,  5 },
    {CMD_VALUE_SEND_CSD,                  RESPONSE_R1,  1 },
    {CMD_VALUE_SEND_CID,                  RESPONSE_R1,  1 },
    {CMD_VALUE_STOP_TRANSMISSION,         RESPONSE_R1,  1 },
    {CMD_VALUE_SEND_STATUS,               RESPONSE_R2,  2 },
    {CMD_VALUE_SET_BLOCKLEN,              RESPONSE_R1,  1 },
    {CMD_VALUE_READ_SINGLE_BLOCK,         RESPONSE_R1,  1 },
    {CMD_VALUE_READ_MULTI_BLOCK,          RESPONSE_R1,  1 },
    {CMD_VALUE_WRITE_SINGLE_BLOCK,        RESPONSE_R1,  1 },
    {CMD_VALUE_WRITE_MULTI_BLOCK,         RESPONSE_R1,  1 },
    {CMD_VALUE_TAG_SECTOR_START,          RESPONSE_R1,  1 },
    {CMD_VALUE_TAG_SECTOR_END,            RESPONSE_R1,  1 },
    {CMD_VALUE_ERASE,                     RESPONSE_R1b, 1 },
    {CMD_VALUE_APP_CMD,                   RESPONSE_R1,  1 },
    {CMD_VALUE_READ_OCR,                  RESPONSE_R7,  5 },
    {CMD_VALUE_CRC_ON_OFF,                RESPONSE_R1,  1 },
    {CMD_VALUE_SD_SEND_OP_COND,           RESPONSE_R1,  1 },
    {CMD_VALUE_SET_WR_BLK_ERASE_COUNT,    RESPONSE_R1,  1 }
};

// *****************************************************************************
// *****************************************************************************
// Section: File Scope Functions
// *****************************************************************************
// *****************************************************************************
static inline uint32_t lDRV_SDSPI_MAKE_HANDLE(
    uint16_t token,
    uint8_t drvIndex,
    uint8_t clientIndex
)
{
    return (((uint32_t)token << 16) | ((uint32_t)drvIndex << 8) | clientIndex);
}

static inline uint16_t lDRV_SDSPI_UPDATE_TOKEN( uint16_t token )
{
    token++;
    if (token >= DRV_SDSPI_TOKEN_MAX)
    {
        token = 1;
    }
    return token;
}

static DRV_SDSPI_CLIENT_OBJ* lDRV_SDSPI_DriverHandleValidate( DRV_HANDLE handle )
{
    /* This function returns the pointer to the client object that is
       associated with this handle if the handle is valid. Returns NULL
       otherwise. */

    uint32_t drvInstance = 0;
    DRV_SDSPI_CLIENT_OBJ* clientObj = NULL;
    DRV_SDSPI_OBJ* dObj = NULL;

    if((handle != DRV_HANDLE_INVALID) && (handle != 0U))
    {
        /* Extract the drvInstance value from the handle */
        drvInstance = ((handle & DRV_SDSPI_INSTANCE_MASK) >> 8);

        if (drvInstance >= DRV_SDSPI_INSTANCES_NUMBER)
        {
            return NULL;
        }

        if ((handle & DRV_SDSPI_INDEX_MASK) >= gDrvSDSPIObj[drvInstance].numClients)
        {
            return NULL;
        }

        /* Extract the client index and obtain the client object */
        clientObj = &((DRV_SDSPI_CLIENT_OBJ *)gDrvSDSPIObj[drvInstance].clientObjPool)[handle & DRV_SDSPI_INDEX_MASK];

        if ((clientObj->clientHandle != handle) || (clientObj->inUse == false))
        {
            return NULL;
        }

        /* Check if the driver is ready for operation */
        dObj = (DRV_SDSPI_OBJ* )&gDrvSDSPIObj[clientObj->drvIndex];
        if (dObj->status != SYS_STATUS_READY)
        {
            return NULL;
        }
    }

    return(clientObj);
}

static void lDRV_SDSPI_UpdateGeometry( DRV_SDSPI_OBJ *dObj )
{
    uint8_t i = 0;

    /* Update the Media Geometry Table */
    for (i = 0; i <= (uint8_t)SYS_MEDIA_GEOMETRY_TABLE_ERASE_ENTRY; i++)
    {
        dObj->mediaGeometryTable[i].blockSize = 512;
        dObj->mediaGeometryTable[i].numBlocks = dObj->discCapacity;
    }

    /* Update the Media Geometry Main Structure */
    dObj->mediaGeometryObj.mediaProperty = (SYS_MEDIA_PROPERTY)((uint32_t)SYS_MEDIA_READ_IS_BLOCKING | (uint32_t)SYS_MEDIA_WRITE_IS_BLOCKING);

    /* Number of read, write and erase entries in the table */
    dObj->mediaGeometryObj.numReadRegions = 1;
    dObj->mediaGeometryObj.numWriteRegions = 1;
    dObj->mediaGeometryObj.numEraseRegions = 1;
    dObj->mediaGeometryObj.geometryTable = (SYS_MEDIA_REGION_GEOMETRY *)&dObj->mediaGeometryTable;
}

static void lDRV_SDSPI_CheckWriteProtectStatus
(
    DRV_SDSPI_OBJ *dObj
)
{
    dObj->isWriteProtected = (uint8_t)false;

#if defined (DRV_SDSPI_ENABLE_WRITE_PROTECT_CHECK)
    /* Check if the Write Protect check is enabled */
    if (DRV_SDSPI_EnableWriteProtectCheck())
    {
        /* Read from the pin */
        dObj->isWriteProtected = (uint8_t)SYS_PORT_PinRead (dObj->writeProtectPin);
    }
#endif
}

static DRV_SDSPI_BUFFER_OBJ* lDRV_SDSPI_FreeBufferObjectGet(DRV_SDSPI_CLIENT_OBJ* clientObj)
{
    uint32_t index;
    DRV_SDSPI_OBJ* dObj = (DRV_SDSPI_OBJ* )&gDrvSDSPIObj[clientObj->drvIndex];
    DRV_SDSPI_BUFFER_OBJ* pBufferObj = (DRV_SDSPI_BUFFER_OBJ*)dObj->bufferObjPool;

    for (index = 0; index < dObj->bufferObjPoolSize; index++)
    {
        if (pBufferObj[index].inUse == false)
        {
            pBufferObj[index].inUse = true;
            pBufferObj[index].next = NULL;

            /* Generate a unique buffer handle consisting of an incrementing
             * token counter, driver index and the buffer index.
             */
            pBufferObj[index].commandHandle = (DRV_SDSPI_COMMAND_HANDLE)lDRV_SDSPI_MAKE_HANDLE(
                dObj->sdspiTokenCount, (uint8_t)clientObj->drvIndex, (uint8_t)index);

            /* Update the token for next time */
            dObj->sdspiTokenCount = lDRV_SDSPI_UPDATE_TOKEN(dObj->sdspiTokenCount);

            return &pBufferObj[index];
        }
    }
    return NULL;
}

static bool lDRV_SDSPI_BufferObjectAddToList(
    DRV_SDSPI_OBJ* dObj,
    DRV_SDSPI_BUFFER_OBJ* bufferObj
)
{
    DRV_SDSPI_BUFFER_OBJ** pBufferObjList;
    bool isFirstBufferInList = false;

    pBufferObjList = (DRV_SDSPI_BUFFER_OBJ**)&(dObj->bufferObjList);

    // Is the buffer object list empty?
    if (*pBufferObjList == NULL)
    {
        *pBufferObjList = bufferObj;
        isFirstBufferInList = true;
    }
    else
    {
        // List is not empty. Iterate to the end of the buffer object list.
        while (*pBufferObjList != NULL)
        {
            if ((*pBufferObjList)->next == NULL)
            {
                // End of the list reached, add the buffer here.
                (*pBufferObjList)->next = bufferObj;
                break;
            }
            else
            {
                pBufferObjList = (DRV_SDSPI_BUFFER_OBJ**)&((*pBufferObjList)->next);
            }
        }
    }

    return isFirstBufferInList;
}

static DRV_SDSPI_BUFFER_OBJ* lDRV_SDSPI_BufferListGet(
    DRV_SDSPI_OBJ* dObj
)
{
    DRV_SDSPI_BUFFER_OBJ* pBufferObj = NULL;

    // Return the element at the head of the linked list
    pBufferObj = (DRV_SDSPI_BUFFER_OBJ*)dObj->bufferObjList;

    return pBufferObj;
}

static void lDRV_SDSPI_RemoveBufferObjFromList(
    DRV_SDSPI_OBJ* dObj
)
{
    DRV_SDSPI_BUFFER_OBJ** pBufferObjList;

    pBufferObjList = (DRV_SDSPI_BUFFER_OBJ**)&(dObj->bufferObjList);

    // Remove the element at the head of the linked list
    if (*pBufferObjList != NULL)
    {
        /* Save the buffer object to be removed. Set the next buffer object as
         * the new head of the linked list. Reset the removed buffer object. */

        DRV_SDSPI_BUFFER_OBJ* temp = *pBufferObjList;
        *pBufferObjList = (*pBufferObjList)->next;
        temp->next = NULL;
        temp->inUse = false;
    }
}

static void lDRV_SDSPI_RemoveClientBuffersFromList(
    DRV_SDSPI_OBJ* dObj,
    DRV_SDSPI_CLIENT_OBJ* clientObj
)
{
    DRV_SDSPI_BUFFER_OBJ** pBufferObjList;
    DRV_SDSPI_BUFFER_OBJ* delBufferObj = NULL;

    pBufferObjList = (DRV_SDSPI_BUFFER_OBJ**)&(dObj->bufferObjList);

    while (*pBufferObjList != NULL)
    {
        // Do not remove the buffer object that is already in process

        if (((*pBufferObjList)->clientHandle == clientObj->clientHandle) &&
                ((*pBufferObjList)->status == DRV_SDSPI_COMMAND_QUEUED))
        {
            // Save the node to be deleted off the list
            delBufferObj = *pBufferObjList;

            // Update the current node to point to the deleted node's next
            *pBufferObjList = (DRV_SDSPI_BUFFER_OBJ*)(*pBufferObjList)->next;

            if (clientObj->eventHandler != NULL)
            {
                /* Call the event handler */
                clientObj->eventHandler((SYS_MEDIA_BLOCK_EVENT)DRV_SDSPI_EVENT_COMMAND_ERROR, delBufferObj->commandHandle, clientObj->context);
            }

            // Reset the deleted node
            delBufferObj->status = DRV_SDSPI_COMMAND_COMPLETED;
            delBufferObj->next = NULL;
            delBufferObj->inUse = false;
        }
        else
        {
            // Move to the next node
            pBufferObjList = (DRV_SDSPI_BUFFER_OBJ**)&((*pBufferObjList)->next);
        }
    }
}

static void lDRV_SDSPI_RemoveBufferObjects (
    DRV_SDSPI_OBJ* dObj
)
{
    DRV_SDSPI_BUFFER_OBJ** pBufferObjList;
    DRV_SDSPI_BUFFER_OBJ* delBufferObj = NULL;
    DRV_SDSPI_CLIENT_OBJ* clientObj = NULL;

    pBufferObjList = (DRV_SDSPI_BUFFER_OBJ**)&(dObj->bufferObjList);

    while (*pBufferObjList != NULL)
    {
        // Save the node to be deleted off the list
        delBufferObj = *pBufferObjList;

        // Update the current node to point to the deleted node's next
        *pBufferObjList = (DRV_SDSPI_BUFFER_OBJ*)(*pBufferObjList)->next;

        /* Get the client object that owns this buffer */
        clientObj = &((DRV_SDSPI_CLIENT_OBJ *)dObj->clientObjPool)[delBufferObj->clientHandle & DRV_SDSPI_INDEX_MASK];

        if (clientObj->eventHandler != NULL)
        {
            /* Call the event handler */
            clientObj->eventHandler((SYS_MEDIA_BLOCK_EVENT)DRV_SDSPI_EVENT_COMMAND_ERROR, delBufferObj->commandHandle, clientObj->context);
        }

        // Reset the deleted node
        delBufferObj->next = NULL;
        delBufferObj->inUse = false;
    }
}

static uint32_t lDRV_SDSPI_ProcessCSD(uint8_t* csdPtr)
{
    uint32_t discCapacity;
    uint8_t cSizeMultiplier;
    uint16_t blockLength;
    uint32_t cSize;
    uint32_t mult;

    /* Extract some fields from the response for computing the card capacity. */
    /* Note: The structure format depends on if it is a CSD V1 or V2 device.
       Therefore, need to first determine version of the specs that the card
       is designed for, before interpreting the individual fields.
     */
    /* Calculate the MDD_SDSPI_finalLBA (see SD card physical layer
       simplified spec 2.0, section 5.3.2).
       In USB mass storage applications, we will need this information
       to correctly respond to SCSI get capacity requests.  Note: method
       of computing MDD_SDSPI_finalLBA TODO depends on CSD structure spec
       version (either v1 or v2).
     */
    if (csdPtr[0] == DRV_SDSPI_DATA_START_TOKEN)
    {
        /* Note: This is a workaround. Some cards issue data start token
        before sending the 16 byte csd data and some don't. */
        csdPtr++;
    }

    if ((csdPtr[0] & DRV_SDSPI_CHECK_V2_DEVICE) != 0U)
    {
        /* Check CSD_STRUCTURE field for v2+ struct device */
        /* Must be a v2 device (or a reserved higher version, that
           doesn't currently exist) */
        /* Extract the C_SIZE field from the response.  It is a 22-bit
           number in bit position 69:48.  This is different from v1.
           It spans bytes 7, 8, and 9 of the response.
         */
        cSize = (((uint32_t)csdPtr[7] & 0x3FU) << 16) | ((uint16_t)csdPtr[8] << 8) | csdPtr[9];
        discCapacity = ((uint32_t)(cSize + 1U) * (uint16_t)(1024u));
    }
    else /* Not a V2 device, Must be a V1 device */
    {
        /* Must be a v1 device. Extract the C_SIZE field from the
           response.  It is a 12-bit number in bit position 73:62.
           Although it is only a 12-bit number, it spans bytes 6, 7,
           and 8, since it isn't byte aligned.
         */
        cSize = ((uint32_t)csdPtr[6] & 0x3U);
        cSize <<= 8;
        cSize |= csdPtr[7];
        cSize <<= 2;
        cSize |= ((uint32_t)csdPtr[8] >> 6);
        /* Extract the C_SIZE_MULT field from the response.  It is a
           3-bit number in bit position 49:47 */
        cSizeMultiplier = (csdPtr[9] & 0x03U) << 1;
        cSizeMultiplier |= ((csdPtr[10] & 0x80U) >> 7);

        /* Extract the BLOCK_LEN field from the response. It is a
           4-bit number in bit position 83:80
         */
        blockLength = ((uint16_t)csdPtr[5] & 0x0FU);
        blockLength = ((uint16_t)1UL << (blockLength - 9U));

        /* Calculate the capacity (see SD card physical layer simplified
           spec 2.0, section 5.3.2). In USB mass storage applications,
           we will need this information to correctly respond to SCSI get
           capacity requests (which will cause MDD_SDSPI_ReadCapacity()
           to get called).
         */

        mult = 1UL << (cSizeMultiplier + 2U);
        discCapacity = (((uint32_t)(cSize + 1U) * mult) * blockLength);
    }

    return discCapacity;
}

/* #1217: an abandoned CMD24/CMD25 leaves the card waiting for data, and it then
 * stores whatever is clocked next -- commands, WINC traffic -- as that sector.
 * dObj->writeInDoubt records that a write command may have reached the card and
 * its data phase has not provably ended. While it is set, lDRV_SDSPI_CommandSend
 * runs this resync instead of sending anything, so no command of any kind can be
 * captured. It runs inside the executor, so its transfers have the #567 bus
 * watchdog at the top of that function. On failure the flag stays set: the
 * command in hand fails and the next one tries again.
 *
 * What the card is doing decides what it needs, and we cannot know which:
 *
 * A CMD24 (DRV_SDSPI_WRITE_IN_DOUBT_SINGLE):
 *
 *  - Waiting for the CMD24 token: 0xFE + 512 x 0xFF + 0xFF 0xFF is a complete
 *    block with a guaranteed-bad CRC (CRC16 of 512 x 0xFF is 0x7FA1). The card
 *    answers 0x0B, programs nothing, and returns to ready.
 *  - Part-way through capturing a block: the 0xFE is taken as data, and the
 *    sequence clocks at least the 514 bytes that end the block. The last two
 *    are 0xFF 0xFF as its CRC, so it fails unless the block happens to hash to
 *    0xFFFF (about 1 in 65,536, on a sector whose write had failed anyway).
 *    When it does, the card programs the captured prefix plus filler and
 *    answers 0x05; lDRV_SDSPI_WriteResyncScanReceived finds the token and logs that sector (#1235).
 *  - Busy programming: it ignores the bus, and we wait it out first. A token
 *    sent into that busy would be lost.
 *  - Not in a write at all: 0xFE has a leading 1, so a byte-aligned command
 *    parser ignores it. A bit-level parser sees start bit 0 and transmit bit 1,
 *    then all ones: CMD63 with a bad CRC7 (host test pins this), which it
 *    rejects. It answers with an R1 that nobody reads, and later 0xFF bytes are
 *    idle.
 *
 * With CRC checking off (SD:PROTect 0) the card checks nothing, so a card
 * waiting for the token PROGRAMS the 0xFF block, and one part-way through a
 * block programs what it captured padded with 0xFF. That sector is still
 * wrong, but it no longer holds the traffic that would otherwise have followed:
 * the mount's CMD17 retries, the CMD10 detect poll, CMD0, WINC frames. That is
 * the #1217 image, reproduced on the bench SanDisk card with CRC off by
 * abandoning one CMD24 after its R1 (2026-11-09). Either way the request that
 * was in doubt is still in hand, so DRV_SDSPI_TASK_READ_WRITE_ABORT re-sends
 * the same CMD24 after this resync (DRV_SDSPI_WRITE_IN_DOUBT_RETRIES), and the
 * sector ends with the intended data whichever state the card was in. The
 * 0xFF block is left only if every retry fails, or if nothing re-sends the
 * write; the request still reports an error then.
 *
 * A CMD25 (DRV_SDSPI_WRITE_IN_DOUBT_MULTI) exists only with CRC off: a
 * CRC-rejected block inside a CMD25 left the bench SanDisk card unresponsive,
 * CMD0 included, until power-cycled, so with CRC on the driver never issues
 * one. The card may be waiting for the next block's token, part-way through a
 * block, busy, or (after a stop token that did go out) not in a write. The
 * resync waits out busy, clocks 514 x 0xFF with NO 0xFE in front, waits out
 * busy again, then sends the stop-tran token 0xFD and waits out its busy:
 *
 *  - Waiting for a token: 0xFF is not a token and is ignored, and 0xFD ends
 *    the write. Nothing is programmed. A 0xFE is left out on purpose: it is
 *    not a CMD25 token, but a card that took it as one would program the
 *    filler into the sector AFTER the last one written, which may be outside
 *    the request and which nothing would re-send.
 *  - Part-way through a block: the 0xFF bytes finish it and, CRC being off,
 *    it is programmed padded with 0xFF. That sector is one the request had
 *    not yet confirmed, so the re-send below rewrites it.
 *  - Not in a write: 0xFF is idle, and 0xFD followed by 0xFF parses at worst
 *    as CMD63 (reserved) with an all-ones argument, answered with an illegal-
 *    command R1 that nobody reads. The resync clocks eight idle bytes after
 *    0xFD, so that frame is complete before anything else is sent.
 *  - Rejected a block (CRC or write error token, whether or not the driver
 *    read it): the card ignores data and tokens until CMD12 (SD Physical
 *    Layer Simplified Specification v6.00, 7.3.3.1). So the resync then sends
 *    CMD12, waits for its R1 (past up to eight 0xFF bytes of NCR) and waits
 *    out its busy; no R1 at all fails the resync and keeps the write in doubt. A card in any other state is out of the
 *    write by then and answers CMD12 with an illegal-command R1.
 *
 * DRV_SDSPI_TASK_READ_WRITE_ABORT re-sends a CMD25 in doubt whole, as a new
 * CMD25 from the request's first block: a block's busy ending inside a CMD25
 * does not prove it was programmed (see there). If every try fails the request
 * reports an error, and this resync ends the write before the next command.
 *
 * With CRC on, a card asked for CRC that refuses CMD59 is never mounted (see
 * DRV_SDSPI_INIT_TURN_ON_CRC), and CMD0, the one thing that turns checking
 * off, cannot be sent past this gate, so a write in doubt keeps CRC on.
 *
 * Bounded: one DRV_SDSPI_WRITE_TIMEOUT_IN_MS budget for all busy waits, plus the
 * #567 watchdog per transfer. The exclusive lock is held only for this attempt.
 */
/* #1217: what the abort sites in lDRV_SDSPI_BufferIOTasks record. Short names,
 * so the log lines that carry them stay inside LOG_E's 125-byte budget. */
static const char* const gDrvSDSPIAbortName[DRV_SDSPI_ABORT_CAUSES] =
{
    "none", "xfer", "xfer-timeout", "spi-add", "timer", "r1", "cmd", "token",
    "busy", "release", "reject",
};

static const char* lDRV_SDSPI_AbortName(uint8_t cause)
{
    return (cause < DRV_SDSPI_ABORT_CAUSES) ? gDrvSDSPIAbortName[cause] : "?";
}

/* 3.11.1: whether a data command's R1 means the card executed it: 0x00, or
 * erase reset alone (DRV_SDSPI_R1_ERASE_RESET). Any other bit is a refusal, as
 * before. Logged, since it follows a misframed command the card took for an
 * erase address; at most eight times per boot, with a running count, so a card
 * that keeps answering it cannot flood the log. Reads, writes and the detect
 * poll's CMD10 use it. Mount commands keep their own checks: a refusal there is
 * retried from CMD0. */
static uint32_t gDrvSDSPIEraseResets = 0U;

static bool lDRV_SDSPI_R1Executed(uint8_t r1, uint8_t cmd)
{
    if (r1 == DRV_SDSPI_R1_ERASE_RESET)
    {
        if (gDrvSDSPIEraseResets < UINT32_MAX)
        {
            gDrvSDSPIEraseResets++;
        }
        if (gDrvSDSPIEraseResets <= 8U)
        {
            LOG_E("SD: CMD%u R1=0x02 (erase reset): executed (#%lu)", (unsigned)cmd,
                  (unsigned long)gDrvSDSPIEraseResets);
        }
        return true;
    }
    return (r1 == 0x00U);
}

/* Abandon the current read/write attempt, recording why. */
static void lDRV_SDSPI_IoAbort(DRV_SDSPI_OBJ* dObj, uint8_t cause)
{
    dObj->ioAbortCause = cause;
    dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
}

/* #1235: the resync's CMD24 block is meant to be rejected when CRC is on.
 * Accepted means the card had captured part of a block and the rest hashed to
 * the 0xFFFF CRC slot: it PROGRAMMED that prefix plus filler as the sector. A
 * re-send of the request in hand rewrites it, but this resync may be for a
 * later request after the one in doubt failed, so say which sector. With CRC
 * off the card programs the resync's block whatever state it was in, by design
 * (see above), and the resolved line already carries its token; that is not
 * the corruption reported here. A CMD25 exists only with CRC off.
 *
 * r5 attribution: a token only counts as a FILLER's when this resync began a
 * filler block, i.e. the original write had NOT clocked its whole block (payload
 * and CRC) to the card. If it had (writeInDoubtBlockSent), the card programmed
 * the ORIGINAL data, and the 0xE5 is that write's own data response, whose read
 * was refused or lost: nothing was programmed that is not meant to be there, and
 * the re-send rewrites the same bytes.
 *
 * r6 origin: when the whole PAYLOAD was clocked (writeInDoubtPayloadClocked)
 * but the CRC was not confirmed (writeInDoubtBlockSent false), the token is of
 * AMBIGUOUS origin. The card either programmed the original payload (the CRC
 * went out, its completion lost; or the resync's FF FF stood in for a CRC16 of
 * 0xFFFF) or filler. It is then neither counted nor called filler; one line
 * says so. A payload completion that is itself lost leaves the flag clear:
 * r7 below covers that.
 *
 * r7 (the lost-completion edge, closed): with the payload's completion NOT
 * observed, the CRC16 of the payload in hand (writeBlockCrc16) decides. The
 * resync's FF FF stands in for the CRC of a block whose CRC16 is 0xFFFF, so
 * the card can have programmed the original payload when all 512 of its
 * bytes were delivered and only the completion was lost: such a token is ORIGIN
 * AMBIGUOUS as well. writeBlockCrc16 is cleared at CMD24 admission and before
 * the payload is armed, so a payload that was never submitted cannot inherit
 * the previous block's 0xFFFF. ACCEPTED COST: a real filler behind a block
 * whose CRC16 is 0xFFFF is logged as ambiguous, not counted.
 *
 * Counted here, once per accepted block, at the moment the token is SEEN: the
 * card programmed the sector when it answered, whether or not the rest of the
 * resync (the flush's remaining reads, the busy waits, CMD12) then finishes. */
static void lDRV_SDSPI_WriteResyncRecordAcceptance(DRV_SDSPI_OBJ* dObj, uint8_t token)
{
    if ((dObj->writeInDoubt == DRV_SDSPI_WRITE_IN_DOUBT_SINGLE) &&
            (dObj->writeInDoubtCrc == true) && (dObj->writeInDoubtBlockSent == false) &&
            ((token & DRV_SDSPI_WRITE_RESPONSE_TOKEN_MASK) == DRV_SDSPI_DATA_ACCEPTED))
    {
        if ((dObj->writeInDoubtPayloadClocked == true) ||
                (dObj->writeBlockCrc16 == 0xFFFFU))
        {
            /* r7: payload completion unobserved and CRC16 0xFFFF: the same
             * ambiguity, since the resync's FF FF can have been the CRC.
             * r6: all 512 payload bytes were clocked, so the card holds the
             * ORIGINAL payload; only the CRC went unconfirmed (its write was
             * refused, or its completion lost). The resync's FF FF can then
             * stand in for the CRC when CRC16 is 0xFFFF, and the card programs
             * the original data; or a lost completion hid a CRC that did go
             * out. Which of the two programmed the sector cannot be told from
             * here, so it is neither counted nor called filler. */
            LOG_E("SD: resync token of ambiguous origin at blk=%lu (#1235)",
                    (unsigned long)dObj->writeInDoubtBlock);
        }
        else
        {
            if (dObj->resyncFillerCount < UINT8_MAX)
            {
                dObj->resyncFillerCount++;
            }
            LOG_E("SD: resync block ACCEPTED: filler programmed at blk=%lu (#1235)",
                    (unsigned long)dObj->writeInDoubtBlock);
        }
    }
}

/* #1235 r5: THE scan, and the only reader of what a resync transfer left in
 * pCmdResp. WHAT to look at was decided when the transfer was ARMED
 * (lDRV_SDSPI_WriteResyncRxReset records resyncRxLen / resyncRxShaped), not
 * derived here from the state the FSM happens to be in, so it reads the right
 * bytes whatever state it is called from and however the transfer ended:
 *  - at the top of lDRV_SDSPI_WriteResyncTasks, once per completed transfer,
 *    BEFORE the branch on how it ended (a transfer that fails after delivering
 *    bytes has still consumed whatever token was among them);
 *  - in lDRV_SDSPI_WriteResyncRxReset, BEFORE the buffer is reused
 *    (inherited = true): what the previous transfer left behind however it
 *    ended, including one DRV_SDSPI_ReleaseBus or the #567 watchdog aborted and
 *    one whose completion was lost. The buffer was cleared to 0xFF when that
 *    transfer was armed, so a byte that is not 0xFF was delivered by the card,
 *    completion or no completion. An ABORTED transfer that DRV_SPI still holds
 *    is marked late (DRV_SDSPI_AbortedXferRecord), and a scan of it does not
 *    retire it: bytes can land after the abort.
 * Every transfer the resync submits, and what is looked at:
 *  - BUSY_CHECK read, BEFORE_BLOCK (every one, first resync included): 1 byte,
 *    token-shaped only (xxx0sss1, SD Physical Layer Simplified Spec 7.3.3.1),
 *    since the busy and the R1 of a lost CMD24 look different. A card one byte
 *    short of a block takes these 0xFF as its last byte, so its token can come
 *    out in them;
 *  - the 0xFE start token (FULL DUPLEX, byte received into pCmdResp[0]): 1 byte,
 *    token-shaped only; the token of a block the BEFORE_BLOCK reads completed;
 *  - the flush's 10-byte reads: all of them, a failed read included;
 *  - BUSY_CHECK read, AFTER_BLOCK: 1 byte;
 *  - the busy reads after the stop token and CMD12, the 0xFD and the CMD12
 *    themselves (CMD25 only): NOT scanned, scanLen 0. A card out of the write
 *    answers CMD12 with an R1 that may read 0x05, which is not an acceptance,
 *    and a CMD25 resync has no acceptance outcome (writeInDoubt stays MULTI).
 * A byte is a token when it is not 0xFF (and shaped, where asked). inherited
 * scans count the acceptance but leave this resync's own resyncToken alone. */
static void lDRV_SDSPI_WriteResyncScanReceived(DRV_SDSPI_OBJ* dObj, bool inherited)
{
    uint32_t i;

    if (dObj->resyncRxUnscanned == false)
    {
        return;
    }
    if ((inherited == false) && (dObj->resyncToken != 0xFFU))
    {
        /* This resync already has its token. */
        if (dObj->resyncRxLate == false)
        {
            dObj->resyncRxUnscanned = false;
        }
        return;
    }
    for (i = 0U; i < (uint32_t)dObj->resyncRxLen; i++)
    {
        const uint8_t b = dObj->pCmdResp[i];
        /* A card that was not in a write may put the R1 of its CMD63 parse
         * (see above) here instead; a mounted card's R1 has the idle bit 0
         * clear, so it never reads as accepted (0x05). */
        if (b == 0xFFU)
        {
            continue;
        }
        if ((dObj->resyncRxShaped == true) && ((b & 0x11U) != 0x01U))
        {
            continue;
        }
        if (inherited == false)
        {
            dObj->resyncToken = b;
        }
        lDRV_SDSPI_WriteResyncRecordAcceptance(dObj, b);
        /* Seen once, counted once: no later look at these bytes. */
        dObj->resyncRxUnscanned = false;
        return;
    }
    if ((inherited == true) || (dObj->resyncRxLate == false))
    {
        /* A completed transfer's bytes are final. An ABORTED one may still
         * deliver more (DRV_SPI holds it), so it stays unscanned until the
         * buffer is reused. */
        dObj->resyncRxUnscanned = false;
    }
}

/* #1235 r5: THE guarded reset of pCmdResp on the resync path, and the one place
 * it is cleared before a transfer receives into it. No resync code writes the
 * buffer, or submits a transfer that will, without calling this first.
 *
 * While an acceptance outcome is unresolved nothing may overwrite an RX buffer
 * until its contents were looked at, and "its contents" include what an ABORTED
 * transfer delivered after the abort (audit r4: a completion lost after the DMA
 * had delivered 0xE5; a late DMA after the #567 watchdog). So the first thing
 * this does is scan whatever the previous transfer left (inherited), and only
 * then clear. rxBytes is how many bytes the next transfer receives into
 * pCmdResp (cleared to 0xFF, so an undelivered byte can never read as a token
 * and a scan may run at any time); scanLen of them are scanned later. */
static void lDRV_SDSPI_WriteResyncRxReset(DRV_SDSPI_OBJ* dObj, uint32_t rxBytes, uint32_t scanLen, bool shaped)
{
    lDRV_SDSPI_WriteResyncScanReceived(dObj, true);
    if (rxBytes > 0U)
    {
        (void) memset(dObj->pCmdResp, 0xFF, rxBytes);
    }
    dObj->resyncRxLen = (uint8_t)scanLen;
    dObj->resyncRxShaped = shaped;
    dObj->resyncRxLate = false;
    dObj->resyncRxUnscanned = (scanLen > 0U);
}

static void lDRV_SDSPI_WriteResyncEnd(DRV_SDSPI_OBJ* dObj, bool resolved)
{
    (void) DRV_SDSPI_CmdResponseTimerStop(dObj);
    dObj->cmdRespTmrFlag = false;

    if (resolved)
    {
        dObj->resyncCount++;
        /* resyncToken low bits 0x0B mean the card rejected the block, which
         * proves it really was waiting: the RCA's step 2, seen in the field. */
        /* LOG_E, not LOG_E_ONCE: the _ONCE macros take a static string only
         * (their ISR branch drops the arguments, Logger.h), and every resync
         * after a fault should be visible in SYST:LOG?, not just the first. */
        LOG_E("SD: write in doubt resynced (type=%u token=0x%02X)",
                (unsigned)dObj->writeInDoubt, (unsigned)dObj->resyncToken);
        dObj->writeInDoubt = DRV_SDSPI_WRITE_IN_DOUBT_NONE;
        dObj->resyncRxUnscanned = false;
        (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
        dObj->cmdState = DRV_SDSPI_CMD_FRAME_PACKET;
    }
    else
    {
        /* One-shot, static string: a stuck-busy card retries this on every
         * command, which LOG_E would turn into a flood. */
        LOG_E_ONCE(LOG_ONCE_SD_WRITE_RESYNC_FAIL, "SD: write in doubt resync failed; retrying (#1217)");
        /* A resync that cannot finish means the bus or the card is not
         * working, not that the write needs another try: spend the current
         * request's re-send budget, so DRV_SDSPI_TASK_READ_WRITE_ABORT reports
         * it instead of holding the bus through more attempts. The next
         * request starts with a fresh budget and resyncs first. */
        dObj->writeInDoubtRetries = DRV_SDSPI_WRITE_IN_DOUBT_RETRIES;
        dObj->cmdResyncFail = true;     /* #1657 */
        /* Raises CS and releases the lock taken in RESYNC_START. */
        dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
    }
}

/* #1235 r5: a receive the SPI driver REFUSED to queue: nothing was submitted,
 * so nothing can arrive in the buffer that was armed for it, and a later look at
 * that buffer would read whatever else put a byte there. The resync fails. */
static void lDRV_SDSPI_WriteResyncSubmitRefused(DRV_SDSPI_OBJ* dObj)
{
    dObj->resyncRxUnscanned = false;
    lDRV_SDSPI_WriteResyncEnd(dObj, false);
}

static void lDRV_SDSPI_WriteResyncBusyRead(DRV_SDSPI_OBJ* dObj)
{
    uint32_t scanLen = 0U;
    bool shaped = false;

    /* What the byte means depends on the stage (see
     * lDRV_SDSPI_WriteResyncScanReceived): before the flush a token-shaped byte
     * of a CRC-on CMD24 resync, after it any byte that is not idle; the busy
     * after the stop token and CMD12 is not scanned. */
    if (dObj->resyncStage == DRV_SDSPI_RESYNC_STAGE_AFTER_BLOCK)
    {
        scanLen = 1U;
    }
    else if ((dObj->resyncStage == DRV_SDSPI_RESYNC_STAGE_BEFORE_BLOCK) &&
            (dObj->writeInDoubt == DRV_SDSPI_WRITE_IN_DOUBT_SINGLE) && (dObj->writeInDoubtCrc == true))
    {
        scanLen = 1U;
        shaped = true;
    }
    else
    {
        /* Not scanned. */
    }
    /* r5: the guarded reset. Scans what the previous transfer left, THEN clears,
     * so a failed read shows an idle byte and never a stale one. */
    lDRV_SDSPI_WriteResyncRxReset(dObj, 1U, scanLen, shaped);
    if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
    {
        dObj->cmdState = DRV_SDSPI_CMD_RESYNC_BUSY_CHECK;
    }
    else
    {
        lDRV_SDSPI_WriteResyncSubmitRefused(dObj);
    }
}

static void lDRV_SDSPI_WriteResyncTasks(DRV_SDSPI_OBJ* dObj)
{
    uint8_t rxByte;
    uint32_t chunk;

    /* Every state but START follows a transfer this FSM submitted. */
    if (dObj->cmdState != DRV_SDSPI_CMD_RESYNC_START)
    {
        if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS)
        {
            return;
        }
        /* #1235 r3: before ANY branch on how the transfer ended. */
        lDRV_SDSPI_WriteResyncScanReceived(dObj, false);
        if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
        {
            lDRV_SDSPI_WriteResyncEnd(dObj, false);
            return;
        }
    }

    switch (dObj->cmdState)
    {
        case DRV_SDSPI_CMD_RESYNC_START:

            if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == false)
            {
                break;
            }
            if (DRV_SDSPI_CmdResponseTimerStart(dObj, DRV_SDSPI_WRITE_TIMEOUT_IN_MS) == false)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                break;
            }
            dObj->cmdRespTmrFlag = true;
            dObj->resyncToken = 0xFFU;
            dObj->resyncIdleReads = 0U;
            dObj->resyncStage = DRV_SDSPI_RESYNC_STAGE_BEFORE_BLOCK;
            lDRV_SDSPI_WriteResyncBusyRead(dObj);
            break;

        case DRV_SDSPI_CMD_RESYNC_FLUSH:

            /* #1235: the flush is clocked as READS, which send 0xFF (DRV_SPI's
             * dummyDataBuffer, drv_spi.c), so the card's answer is heard. A card
             * that had captured part of a block finishes it inside the flush and
             * its data-response token comes out there, not after: a write-only
             * flush discarded it and resyncToken read 0xFF. The chunk just read
             * was scanned at the top of this function. */
            if (dObj->resyncFlushLeft == 0U)
            {
                dObj->resyncIdleReads = 0U;
                dObj->resyncStage = DRV_SDSPI_RESYNC_STAGE_AFTER_BLOCK;
                lDRV_SDSPI_WriteResyncBusyRead(dObj);
                break;
            }
            /* Chunked into the existing 16-byte command buffer (chunks are
             * MEDIA_INIT_ARRAY_SIZE, 10): a 514-byte buffer for this rare path
             * would be a new static, and RAM here is paid for by trimming the
             * streaming pool (MEMORY_ARCHITECTURE.md). */
            chunk = (dObj->resyncFlushLeft > MEDIA_INIT_ARRAY_SIZE) ? MEDIA_INIT_ARRAY_SIZE : dObj->resyncFlushLeft;
            lDRV_SDSPI_WriteResyncRxReset(dObj, chunk, chunk, false);
            if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, chunk) == true)
            {
                dObj->resyncFlushLeft -= (uint16_t)chunk;
            }
            else
            {
                lDRV_SDSPI_WriteResyncSubmitRefused(dObj);
            }
            break;

        case DRV_SDSPI_CMD_RESYNC_BUSY_CHECK:

            /* The byte was scanned for the token at the top of this function. */
            rxByte = dObj->pCmdResp[0];

            if (dObj->resyncStage == DRV_SDSPI_RESYNC_STAGE_CMD12_R1)
            {
                /* An R1 has bit 7 clear; up to eight 0xFF bytes (NCR) come
                 * first, and must not be counted as the card being idle, or
                 * the resync ends inside CMD12's busy and the next command
                 * is ignored (audit round 3). The byte after CMD12 is a stuff
                 * byte only when a read is being stopped: the card drives
                 * 0xFF there during a write, so it needs no special case. */
                if ((rxByte & 0x80U) == 0U)
                {
                    dObj->resyncIdleReads = 0U;
                    dObj->resyncStage = DRV_SDSPI_RESYNC_STAGE_AFTER_CMD12;
                    lDRV_SDSPI_WriteResyncBusyRead(dObj);
                }
                else if (++dObj->resyncIdleReads >= DRV_SDSPI_RESYNC_CMD12_R1_READS)
                {
                    /* No answer at all: the card cannot be known to be out
                     * of the write, so the write stays in doubt. */
                    lDRV_SDSPI_WriteResyncEnd(dObj, false);
                }
                else
                {
                    lDRV_SDSPI_WriteResyncBusyRead(dObj);
                }
                break;
            }

            if (rxByte == 0x00U)
            {
                dObj->resyncIdleReads = 0U;
                if (dObj->cmdRespTmrExpired == true)
                {
                    lDRV_SDSPI_WriteResyncEnd(dObj, false);
                    break;
                }
                lDRV_SDSPI_WriteResyncBusyRead(dObj);
                break;
            }

            /* Two non-zero reads, not one: the first after a block can be the
             * data-response token, with busy still to come. After the stop
             * token, eight: to a card that was not in a write, 0xFD and the
             * 0xFF bytes after it start a CMD63 frame (see the CMD25 notes
             * above), and a command sent before that frame's 48 bits are in
             * would be swallowed by it. */
            dObj->resyncIdleReads++;
            if (dObj->resyncIdleReads <
                    ((dObj->resyncStage == DRV_SDSPI_RESYNC_STAGE_AFTER_STOP) ? 8U : 2U))
            {
                lDRV_SDSPI_WriteResyncBusyRead(dObj);
                break;
            }

            if (dObj->resyncStage == DRV_SDSPI_RESYNC_STAGE_BEFORE_BLOCK)
            {
                dObj->resyncFlushLeft = (uint16_t)(DRV_SDSPI_MEDIA_BLOCK_SIZE + 2U);
                if (dObj->writeInDoubt == DRV_SDSPI_WRITE_IN_DOUBT_MULTI)
                {
                    /* No 0xFE: see the CMD25 notes above. The busy read just
                     * completed, so RESYNC_FLUSH proceeds at once. */
                    dObj->cmdState = DRV_SDSPI_CMD_RESYNC_FLUSH;
                    break;
                }
                /* #1235 r4: FULL DUPLEX. The card answers a block it finished
                 * during the clocks that follow its last byte, and the first of
                 * them is this one: a write-only transfer clocks MISO into a
                 * dummy buffer, so a token the previous resync's flush left
                 * unread (this resync's BEFORE_BLOCK reads supplied the CRC that
                 * completed the block) went out here and was lost. The byte to
                 * send is at [1] and the byte received lands at [0]; the guarded
                 * reset scans what the last transfer left, then clears [0] to an
                 * idle 0xFF, so an exit that scans it before the transfer
                 * completed never sees the last busy byte. It arms a 1-byte,
                 * token-shaped scan, run at the first RESYNC_FLUSH pass. */
                lDRV_SDSPI_WriteResyncRxReset(dObj, 1U, 1U, true);
                dObj->pCmdResp[1] = DRV_SDSPI_DATA_START_TOKEN;
                dObj->cmdState = DRV_SDSPI_CMD_RESYNC_FLUSH;
                if (DRV_SDSPI_SPIWriteRead(dObj, &dObj->pCmdResp[1], dObj->pCmdResp, 1) == false)
                {
                    lDRV_SDSPI_WriteResyncSubmitRefused(dObj);
                }
            }
            else if ((dObj->resyncStage == DRV_SDSPI_RESYNC_STAGE_AFTER_BLOCK) &&
                    (dObj->writeInDoubt == DRV_SDSPI_WRITE_IN_DOUBT_MULTI))
            {
                /* Any block the card was in is finished; end the CMD25. */
                dObj->resyncIdleReads = 0U;
                dObj->resyncStage = DRV_SDSPI_RESYNC_STAGE_AFTER_STOP;
                dObj->cmdState = DRV_SDSPI_CMD_RESYNC_STOP;
                lDRV_SDSPI_WriteResyncRxReset(dObj, 0U, 0U, false);
                dObj->pCmdResp[0] = DRV_SDSPI_DATA_STOP_TRAN_TOKEN;
                if (DRV_SDSPI_SPIWrite(dObj, dObj->pCmdResp, 1) == false)
                {
                    lDRV_SDSPI_WriteResyncEnd(dObj, false);
                }
            }
            else if (dObj->resyncStage == DRV_SDSPI_RESYNC_STAGE_AFTER_STOP)
            {
                /* Then CMD12: a card that rejected a block of the CMD25 (CRC
                 * or write error token) hears only CMD12 (SD Physical Layer
                 * Simplified Specification v6.00, 7.3.3.1), and the reject
                 * token may itself be what was lost. Every other card state
                 * is out of the write by now, and answers CMD12 with an
                 * illegal-command R1 that nobody reads. */
                dObj->resyncIdleReads = 0U;
                dObj->resyncStage = DRV_SDSPI_RESYNC_STAGE_CMD12_R1;
                dObj->cmdState = DRV_SDSPI_CMD_RESYNC_STOP;
                lDRV_SDSPI_WriteResyncRxReset(dObj, 0U, 0U, false);
                /* 3.11.1: the leading 0xFF of every frame (DRV_SDSPI_PACKET_SIZE). */
                dObj->pCmdResp[0] = 0xFFU;
                dObj->pCmdResp[1] = ((uint8_t)CMD_VALUE_STOP_TRANSMISSION | DRV_SDSPI_TRANSMIT_SET);
                dObj->pCmdResp[2] = 0U;
                dObj->pCmdResp[3] = 0U;
                dObj->pCmdResp[4] = 0U;
                dObj->pCmdResp[5] = 0U;
                dObj->pCmdResp[6] = (uint8_t)((uint8_t)(DRV_SDSPI_Crc7(&dObj->pCmdResp[1], 5U) << 1) | 1U);
                if (DRV_SDSPI_SPIWrite(dObj, dObj->pCmdResp, DRV_SDSPI_PACKET_SIZE) == false)
                {
                    lDRV_SDSPI_WriteResyncEnd(dObj, false);
                }
            }
            else
            {
                /* The whole sequence was clocked with the card selected and it
                 * is not busy, so it cannot still be in the data phase. */
                lDRV_SDSPI_WriteResyncEnd(dObj, true);
            }
            break;

        case DRV_SDSPI_CMD_RESYNC_STOP:

            /* The stop token or CMD12 went out: wait out the card's busy. */
            lDRV_SDSPI_WriteResyncBusyRead(dObj);
            break;

        default:
            /* Nothing to do */
            break;
    }
}

/* #1657: count one attached-card detect poll at its outcome (kind 0 = the CID
 * matched; 'R', 'F', 'T', 'X', 'W', 'C' = the failures DRV_SDSPI_DETECT_STATS
 * documents), split by what its first transfer followed on the bus. Every
 * update is in one critical section, so DRV_SDSPI_GetDetectStats never sees a
 * poll half counted. The ring keeps this command's R1 for 'R', 'F', 'T' and
 * 'C', and 0x00 for 'X', 'W' and 'A' ('A' is a poll abandoned mid-command,
 * whose R1, if any, the command never got to judge). Diagnostics only: every
 * caller takes the same branch it took before. SD task only (DRV_SDSPI_
 * ReleaseBus, which also counts a poll, is called from the SD task too). */
static void lDRV_SDSPI_DetectPollDone(DRV_SDSPI_OBJ* const dObj, uint8_t kind)
{
    bool other = false;
    uint8_t lastTx = 0xFFU;
    /* A record with no submit accepted since the arm is not this poll's: see
     * detXferAccepted in drv_sdspi_local.h. */
    const bool captured = dObj->detXferAccepted &&
                          DRV_SPI_HandoverGet(dObj->spiDrvHandle, &other, &lastTx);
    const bool afterOther = captured && other;
    const bool bit0 = captured && ((lastTx & 0x01U) == 0U);
    const uint8_t r1 = ((kind == (uint8_t)'X') || (kind == (uint8_t)'W') ||
                        (kind == (uint8_t)'A'))
                       ? 0x00U : dObj->cmdResponse.response1.byte;
    OSAL_CRITSECT_DATA_TYPE crit;
    uint32_t idx;

    crit = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
    dObj->detPolls++;
    if (!captured)
    {
        dObj->detPollsUncaptured++;
    }
    if (afterOther)
    {
        dObj->detPollsAfterOther++;
    }
    if (bit0)
    {
        dObj->detPollsLastBit0++;
    }
    if (kind != 0U)
    {
        dObj->detFails++;
        switch (kind)
        {
            case (uint8_t)'R': dObj->detFailR1++;      break;
            case (uint8_t)'F': dObj->detFailNoReply++; break;
            case (uint8_t)'C': dObj->detFailCid++;     break;
            case (uint8_t)'A': dObj->detFailReleased++; break;
            default:           dObj->detFailCmd++;     break;   /* 'T', 'X', 'W' */
        }
        if (afterOther)
        {
            dObj->detFailsAfterOther++;
        }
        if (bit0)
        {
            dObj->detFailsLastBit0++;
        }
        idx = dObj->detRingSeq % DRV_SDSPI_DETECT_RING_LEN;
        dObj->detRingKind[idx] = kind;
        dObj->detRingR1[idx] = r1;
        dObj->detRingSeq++;
    }
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, crit);
}

/* #1657: kind of a failed CMD10 (DRV_SDSPI_CMD_EXEC_ERROR), from the flags
 * DRV_SDSPI_CMD_FRAME_PACKET clears: 'W' a resync of a write in doubt ran in
 * its place and failed; 'F' it ran out of NCR tries (every R1 byte was 0xFF:
 * the card never answered); 'T' its R1 arrived but a later transfer (the 8
 * trailing clocks) failed or was refused; 'X' it failed before any R1 (a
 * refused or failed command transfer, an aborted transfer pending, or a
 * resync whose timer could not start). Not
 * response1.byte, which nothing resets per command. */
static uint8_t lDRV_SDSPI_DetectCmdErrorKind(const DRV_SDSPI_OBJ* const dObj)
{
    uint8_t kind = (uint8_t)'X';

    if (dObj->cmdResyncFail)
    {
        kind = (uint8_t)'W';
    }
    else if (dObj->cmdNoReply)
    {
        kind = (uint8_t)'F';
    }
    else if (dObj->cmdR1Read)
    {
        kind = (uint8_t)'T';
    }
    else
    {
        /* 'X' */
    }
    return kind;
}

static void lDRV_SDSPI_CommandSend
(
    SYS_MODULE_OBJ object,
    DRV_SDSPI_COMMANDS command,
    uint32_t address
)
{
    DRV_SDSPI_OBJ* dObj = (DRV_SDSPI_OBJ*)&gDrvSDSPIObj[object];
    uint8_t endianArray[4];

    /* #567 extension (DAQiFi, #WINC-recovery 2026-07-02): the original #567
     * watchdogs covered the detect and buffer-IO waits, but a lost SPI
     * completion inside THIS executor's wait states (CHECK_TRANSFER_COMPLETE,
     * EXEC_CHECK_COMPLETION, response reads, ...) was bench-observed to
     * freeze the FSM forever while holding the shared SPI0 bus exclusive at
     * depth 2 — every WINC transfer is then rejected until reboot (WiFi FW
     * version 0.0.0 / dead sockets / NACKed WINC flash updates). One generic
     * watchdog here covers every wait state: while a submitted transfer is
     * pending, arm the bus-completion timer; on expiry force the ERROR status
     * so the state's existing ERROR branch routes to CONFIRM_EXEC_ERROR,
     * which releases the exclusive lock. */
    if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS)
    {
        if (dObj->spiXferTimerFlag == false)
        {
            if (DRV_SDSPI_SpiXferTimerStart(dObj, DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS) == true)
            {
                dObj->spiXferTimerFlag = true;
            }
            else
            {
                DRV_SDSPI_AbortedXferRecord(dObj);
                dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
            }
        }
        else if (dObj->spiXferTimerExpired == true)
        {
            /* With the completion-correlation race fixed (#567 rework in
             * DRV_SDSPI_SPIDriverEventHandler), an expiry here means a
             * genuinely lost completion — rare; capped logging regardless. */
            static uint8_t sCmdTimeoutLogs = 0;
            dObj->spiXferTimerFlag = false;
            if (sCmdTimeoutLogs < 4U)
            {
                sCmdTimeoutLogs++;
                LOG_E("SD: cmd bus-completion timeout - forcing error path");
            }
            DRV_SDSPI_AbortedXferRecord(dObj);
            dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
        }
        else
        {
            /* Timer armed and still counting. */
        }
    }
    else if (dObj->spiXferTimerFlag == true)
    {
        (void) DRV_SDSPI_SpiXferTimerStop(dObj);
        dObj->spiXferTimerFlag = false;
    }

    switch (dObj->cmdState)
    {
        case DRV_SDSPI_CMD_FRAME_PACKET:

            /* #1657: a new attempt at this command; see drv_sdspi_local.h. */
            dObj->cmdNoReply = false;
            dObj->cmdR1Read = false;
            dObj->cmdResyncFail = false;

            /* #1337: the frame is built here and sent from SEND_PACKET, maybe
             * passes later. Built while an aborted transfer is pending, it
             * could be overwritten by that transfer's landing in between, and
             * then sent: so it is not built, and the command fails as a
             * refused submit does. */
            if (DRV_SDSPI_AbortedXferPending(dObj))
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                break;
            }

            /* #1217: nothing goes to a card that may be waiting for write data. */
            if (dObj->writeInDoubt != DRV_SDSPI_WRITE_IN_DOUBT_NONE)
            {
                dObj->cmdState = DRV_SDSPI_CMD_RESYNC_START;
                break;
            }

            dObj->cmdRespTmrFlag = false;

            /* SD card follows big-endian format */
            (void) memcpy((void *)endianArray, (const void *)&address, sizeof(endianArray));

            /* Form the packet: one 0xFF, then the frame, in ONE transfer so
             * that CS falls before the 0xFF (DRV_SDSPI_PACKET_SIZE). */
            dObj->pCmdResp[0] = 0xFFU;
            dObj->pCmdResp[1] = ((uint8_t)gDrvSDSPICmdTable[command].commandCode | DRV_SDSPI_TRANSMIT_SET);
            dObj->pCmdResp[2] = endianArray[3];
            dObj->pCmdResp[3] = endianArray[2];
            dObj->pCmdResp[4] = endianArray[1];
            dObj->pCmdResp[5] = endianArray[0];
            /* #1217: CRC checking is on from CMD59 onward, so every frame needs
             * its real CRC7 and end bit. */
            dObj->pCmdResp[6] = (uint8_t)((uint8_t)(DRV_SDSPI_Crc7(&dObj->pCmdResp[1], 5U) << 1) | 1U);

            dObj->ncrTries = DRV_SDSPI_COMMAND_RESPONSE_TRIES;

            dObj->cmdState = DRV_SDSPI_CMD_SEND_PACKET;
            break;

        case DRV_SDSPI_CMD_SEND_PACKET:

            if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == false)
            {
                break;
            }

            /* #1217: set BEFORE the frame goes out. The failure being guarded
             * is losing this command's R1, so "the card accepted it" can never
             * be what sets this. */
            /* Both SD:PROTect modes: with CRC off the resync may program a
             * 0xFF block, and the retry in DRV_SDSPI_TASK_READ_WRITE_ABORT
             * then rewrites it (see lDRV_SDSPI_WriteResyncEnd). */
            if (command == DRV_SDSPI_WRITE_SINGLE_BLOCK)
            {
                dObj->writeInDoubt = DRV_SDSPI_WRITE_IN_DOUBT_SINGLE;
                /* #1235: for the report if the resync's block is programmed.
                 * Standard-capacity cards take a byte address (blockStart is
                 * shifted at BUFFER_IO_CHECK_DEVICE); log the block number. */
                dObj->writeInDoubtCrc = dObj->crcEnabled;
                dObj->writeInDoubtBlockSent = false;
                dObj->writeInDoubtPayloadClocked = false;
                /* r7: no CRC16 yet for THIS write; see RecordAcceptance. */
                dObj->writeBlockCrc16 = DRV_SDSPI_CRC16_UNSET;
                dObj->resyncRxUnscanned = false;
                dObj->writeInDoubtBlock = (dObj->sdCardType == DRV_SDSPI_MODE_NORMAL) ?
                        (address / DRV_SDSPI_MEDIA_BLOCK_SIZE) : address;
            }
            else if (command == DRV_SDSPI_WRITE_MULTI_BLOCK)
            {
                dObj->writeInDoubt = DRV_SDSPI_WRITE_IN_DOUBT_MULTI;
            }
            else
            {
                /* Not a write */
            }

            /* Write the framed packet to the card */
            if (DRV_SDSPI_SPIWrite(dObj, dObj->pCmdResp, DRV_SDSPI_PACKET_SIZE) == false)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                break;
            }

            if (command != DRV_SDSPI_STOP_TRANSMISSION)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CHECK_TRANSFER_COMPLETE;
            }
            else
            {
                /* Do an extra read for this command */
                dObj->cmdState = DRV_SDSPI_CMD_CHECK_SPL_CASE;
            }
            break;

        case DRV_SDSPI_CMD_CHECK_SPL_CASE:
            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                /* Do a dummy read */
                if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
                {
                    dObj->cmdState = DRV_SDSPI_CMD_CHECK_TRANSFER_COMPLETE;
                }
                else
                {
                    dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                }
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_CHECK_TRANSFER_COMPLETE:

            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
                {
                    /* Act as per the response type */
                    dObj->cmdState = DRV_SDSPI_CMD_CHECK_RESP_TYPE;
                }
                else
                {
                    dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                }
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_CHECK_RESP_TYPE:

            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                dObj->cmdResponse.response1.byte = dObj->pCmdResp[0];

                if (dObj->cmdResponse.response1.byte == DRV_SDSPI_MMC_FLOATING_BUS)
                {
                    dObj->ncrTries--;

                    if (dObj->ncrTries == 0U)
                    {
                        /* Abort the command operation. */
                        dObj->cmdNoReply = true;    /* #1657 */
                        dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                    }
                    else
                    {
                        dObj->cmdState = DRV_SDSPI_CMD_CHECK_TRANSFER_COMPLETE;
                    }
                    break;
                }

                /* Received the response */
                dObj->cmdR1Read = true;     /* #1657 */

                switch (gDrvSDSPICmdTable[command].responseType)
                {
                    case RESPONSE_R1:
                        /* Device requires at least 8 clock pulses after the response
                           has been sent, before it can process the next command.
                           CS may be high or low */
                        if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp,
                                DRV_SDSPI_SEND_8_CLOCKS) == true)
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_EXEC_CHECK_COMPLETION;
                        }
                        else
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                        }
                        break;

                    case RESPONSE_R2:

                        /* We already received the first byte, just make sure it is in the
                           correct location in the structure. */
                        dObj->cmdResponse.response2.byte1 = dObj->cmdResponse.response1.byte;

                        /* Fetch the second byte of the response. */
                        if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_HANDLE_R2_RESPONSE;
                        }
                        else
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                        }
                        break;

                    case RESPONSE_R1b:

                        /* Keep trying to read from the media, until it signals it is no longer
                           busy. It will continuously send 0x00 bytes until it is not busy.
                           A non-zero value means it is ready for the next command.
                           The R1b response is received after a CMD12,  CMD_STOP_TRANSMISSION
                           command, where the media card may be busy writing its internal buffer
                           to the flash memory.  This can typically take a few milliseconds,
                           with a recommended maximum time-out of 250ms or longer for SD cards.
                         */
                        if (DRV_SDSPI_SPIRead(dObj, (uint8_t*)dObj->pCmdResp, 1) == true)
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_R1B_READ_BACK;
                        }
                        else
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                        }
                        break;

                    case RESPONSE_R7:

                        /* Fetch the other four bytes of the R3 or R7 response. */
                        /* Note: The SD card argument response field is 32-bit, big endian format.
                           However, the C compiler stores 32-bit values in little endian in RAM.
                           When writing to the bytes, make sure the order it gets stored in is correct. */
                        if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 4) == true)
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_HANDLE_R7_RESPONSE;
                        }
                        else
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                        }
                        break;

                    case RESPONSE_R3:
                    default:
                            /* Nothing to do */
                        break;
                }
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_R1B_READ_BACK:
            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                dObj->cmdResponse.response1.byte = dObj->pCmdResp[0];

                if (dObj->cmdResponse.response1.byte != 0x00U)
                {
                    /* Received the response. Stop the timer */
                    (void) DRV_SDSPI_CmdResponseTimerStop(dObj);
                    dObj->cmdRespTmrFlag = false;

                    /* Device requires at least 8 clock pulses after the response
                       has been sent, before it can process the next command.
                       CS may be high or low */
                    if (DRV_SDSPI_SPIWrite(dObj, dObj->pClkPulseData, DRV_SDSPI_SEND_8_CLOCKS) == false)
                    {
                        dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                    }
                    else
                    {
                        dObj->cmdState = DRV_SDSPI_CMD_EXEC_CHECK_COMPLETION;
                    }
                }
                else
                {
                    if (dObj->cmdRespTmrFlag == false)
                    {
                        if (DRV_SDSPI_CmdResponseTimerStart(dObj, DRV_SDSPI_R1B_RESP_TIMEOUT) == false)
                        {
                            dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                            break;
                        }
                        dObj->cmdRespTmrFlag = true;
                    }

                    if (dObj->cmdRespTmrExpired == true)
                    {
                        /* Abort the command operation. */
                        dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                        dObj->cmdRespTmrFlag = false;
                        break;
                    }

                    if (DRV_SDSPI_SPIRead(dObj, (uint8_t*)dObj->pCmdResp, 1) == true)
                    {
                        dObj->cmdState = DRV_SDSPI_CMD_R1B_READ_BACK;
                    }
                    else
                    {
                        (void) DRV_SDSPI_CmdResponseTimerStop(dObj);
                        dObj->cmdRespTmrFlag = false;
                        dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                    }
                }
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_HANDLE_R2_RESPONSE:

            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                dObj->cmdResponse.response2.byte1 = dObj->pCmdResp[0];
                /* Device requires at least 8 clock pulses after the response
                   has been sent, before if can process the next command.
                   CS may be high or low */
                if (DRV_SDSPI_SPIWrite(dObj, dObj->pClkPulseData, DRV_SDSPI_SEND_8_CLOCKS) == false)
                {
                    dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                }
                else
                {
                    dObj->cmdState = DRV_SDSPI_CMD_EXEC_CHECK_COMPLETION;
                }
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_HANDLE_R7_RESPONSE:

            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                /* Handle the endianness */
                dObj->cmdResponse.response7.bytewise.argument.ocrRegisterByte0 =
                    dObj->pCmdResp[3];
                dObj->cmdResponse.response7.bytewise.argument.ocrRegisterByte1 =
                    dObj->pCmdResp[2];
                dObj->cmdResponse.response7.bytewise.argument.ocrRegisterByte2 =
                    dObj->pCmdResp[1];
                dObj->cmdResponse.response7.bytewise.argument.ocrRegisterByte3 =
                    dObj->pCmdResp[0];

                /* Device requires at least 8 clock pulses after the response
                   has been sent, before if can process the next command.
                   CS may be high or low */
                if (DRV_SDSPI_SPIWrite(dObj, dObj->pClkPulseData, DRV_SDSPI_SEND_8_CLOCKS) == false)
                {
                    dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
                }
                else
                {
                    dObj->cmdState = DRV_SDSPI_CMD_EXEC_CHECK_COMPLETION;
                }
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_EXEC_CHECK_COMPLETION:

            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_COMPLETE;
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_CONFIRM_COMPLETE:
            dObj->cmdState = DRV_SDSPI_CMD_EXEC_IS_COMPLETE;
            (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
            break;

        case DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR:
            dObj->cmdState = DRV_SDSPI_CMD_EXEC_ERROR;
            /* #1217: a lost completion leaves CS low, and the lock is about to
             * let WINC traffic onto the bus. Same hazard as DRV_SDSPI_ReleaseBus.
             * No newer SD transfer can be live: this FSM submits them. */
            SYS_PORT_PinSet(dObj->chipSelectPin);
            (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
            break;

        case DRV_SDSPI_CMD_RESYNC_START:
        case DRV_SDSPI_CMD_RESYNC_FLUSH:
        case DRV_SDSPI_CMD_RESYNC_BUSY_CHECK:
        case DRV_SDSPI_CMD_RESYNC_STOP:
            lDRV_SDSPI_WriteResyncTasks(dObj);
            break;

        case DRV_SDSPI_CMD_EXEC_ERROR:
        case DRV_SDSPI_CMD_EXEC_IS_COMPLETE:
            /* This code will be the first case statement getting executed on calling
               _DRV_SDSPI_CommandSend function, except first time */
            dObj->cmdState = DRV_SDSPI_CMD_FRAME_PACKET;
            break;

        default:
                /* Nothing to do */
            break;
    }
}

/* #1706: the bus-completion watchdog for the data waits outside the command
 * executor, which polled spiTransferStatus with no timer: the detect poll's
 * CID read (DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT) and media init's
 * clock-ramp write, speed-change read, CSD read and CID read. A lost DMA
 * completion there stopped the FSM for good: all SD I/O queues behind it, and
 * four of the five hold the shared SPI bus exclusive. On expiry (or if the
 * timer will not start) it takes the #567 path: record the stuck transfer,
 * raise CS as DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR does, and report ERROR, which
 * each caller already handles. The status is read once and returned, so a
 * completion that lands between this check and the caller's test cannot leave
 * the timer armed into the next wait. Logged at most four times per boot. */
static uint8_t gDrvSDSPIDataTimeoutLogs = 0U;

static DRV_SDSPI_SPI_TRANSFER_STATUS lDRV_SDSPI_DataWaitStatus(DRV_SDSPI_OBJ* const dObj, const char* const where)
{
    const DRV_SDSPI_SPI_TRANSFER_STATUS status = dObj->spiTransferStatus;
    bool expired = false;

    if (status != DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS)
    {
        if (dObj->spiXferTimerFlag == true)
        {
            (void) DRV_SDSPI_SpiXferTimerStop(dObj);
            dObj->spiXferTimerFlag = false;
        }
        return status;
    }
    if (dObj->spiXferTimerFlag == false)
    {
        if (DRV_SDSPI_SpiXferTimerStart(dObj, DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS) == true)
        {
            dObj->spiXferTimerFlag = true;
        }
        else
        {
            expired = true;
        }
    }
    else if (dObj->spiXferTimerExpired == true)
    {
        dObj->spiXferTimerFlag = false;
        expired = true;
    }
    else
    {
        /* Timer armed and still counting. */
    }
    if (expired == false)
    {
        return DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS;
    }
    if (gDrvSDSPIDataTimeoutLogs < 4U)
    {
        gDrvSDSPIDataTimeoutLogs++;
        LOG_E("SD: %s bus-completion timeout - forcing error path", where);
    }
    DRV_SDSPI_AbortedXferRecord(dObj);
    SYS_PORT_PinSet(dObj->chipSelectPin);
    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
    return DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
}

static DRV_SDSPI_ATTACH lDRV_SDSPI_MediaCommandDetect
(
    SYS_MODULE_OBJ object
)
{
    DRV_SDSPI_ATTACH cardStatus = DRV_SDSPI_IS_DETACHED;
    DRV_SDSPI_OBJ* dObj = (DRV_SDSPI_OBJ*)&gDrvSDSPIObj[object];
    DRV_SDSPI_SPI_TRANSFER_STATUS xferStatus;

    switch (dObj->cmdDetectState)
    {
        case DRV_SDSPI_CMD_DETECT_START_INIT:

            /* If the SPI module is not enabled, then the media has evidently not
               been initialized.  Try to send CMD0 and CMD13 to reset the device and
               get it into SPI mode (if present), and then request the status of
               the media.  If this times out, then the card is presumably not
               physically present */

            dObj->sdState = TASK_STATE_CARD_STATUS;

            if (DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, dObj->chipSelectPin) == true)
            {
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
            }
            else
            {
                dObj->sdState = TASK_STATE_IDLE;
            }
            break;

        case DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD:

            /* Send CMD0 to reset the media. If the card is physically present,
               then we should get a valid response. Toggle chip select, to make
               media abandon whatever it may have been doing before.  This ensures
               the CMD0 is sent freshly after CS is asserted low, minimizing risk
               of SPI clock pulse master/slave synchronization problems, due to
               possible application noise on the SCK line. */

            /* Send some "extraneous" clock pulses.  If a previous command was
               terminated before it completed normally, the card might not have
               received the required clocking following the transfer. */

            if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == true)
            {
                dObj->sdState = TASK_STATE_CARD_STATUS;

                if (DRV_SDSPI_SPIWriteWithChipSelectDisabled(dObj, dObj->pClkPulseData,
                            MEDIA_INIT_ARRAY_SIZE) == true)
                {
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_WAIT_TRANSFER_COMPLETE;
                }
                else
                {
                    /* DAQiFi fix (#WINC-recovery): the write was rejected, so
                     * this state re-enters next iteration and would take the
                     * exclusive lock AGAIN — the recursive count ratchets and
                     * the shared bus never releases (kills the WINC client).
                     * Release the count taken above; sdState stays
                     * CARD_STATUS so the caller doesn't double-unlock. */
                    (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
                    LOG_E("SDDET: clk-pulse write rejected; exclusive lock rolled back");
                }
            }
            break;

        case DRV_SDSPI_CMD_DETECT_WAIT_TRANSFER_COMPLETE:

            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                /* #567: detect transfer done — disarm the watchdog. */
                if (dObj->spiXferTimerFlag == true)
                {
                    (void) DRV_SDSPI_SpiXferTimerStop(dObj);
                    dObj->spiXferTimerFlag = false;
                }
                /* Re-enable Chip Select */
                (void) DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, dObj->chipSelectPin);
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_RESET_SDCARD;
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                if (dObj->spiXferTimerFlag == true)
                {
                    (void) DRV_SDSPI_SpiXferTimerStop(dObj);
                    dObj->spiXferTimerFlag = false;
                }
                /* Re-enable Chip Select */
                (void) DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, dObj->chipSelectPin);
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                dObj->sdState = TASK_STATE_IDLE;
            }
            else
            {
                /* #567: same lost-completion hazard as the buffer-IO wait. A
                 * never-firing callback here leaves mediaState latched
                 * DETACHED (the "No SD Card Detected" face) while holding the
                 * bus. On timeout, behave like the ERROR branch: re-enable CS
                 * and retry detection so a transient completion loss self-heals
                 * instead of wedging until power-cycle. */
                if (dObj->spiXferTimerFlag == false)
                {
                    if (DRV_SDSPI_SpiXferTimerStart(dObj, DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS) == false)
                    {
                        DRV_SDSPI_AbortedXferRecord(dObj);
                        (void) DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, dObj->chipSelectPin);
                        dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                        dObj->sdState = TASK_STATE_IDLE;
                        break;
                    }
                    dObj->spiXferTimerFlag = true;
                }
                else if (dObj->spiXferTimerExpired == true)
                {
                    dObj->spiXferTimerFlag = false;
                    DRV_SDSPI_AbortedXferRecord(dObj);
                    (void) DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, dObj->chipSelectPin);
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                    dObj->sdState = TASK_STATE_IDLE;
                }
                else
                {
                    /* Still waiting, timer running. Nothing to do. */
                }
            }
            break;

        case DRV_SDSPI_CMD_DETECT_RESET_SDCARD:

            lDRV_SDSPI_CommandSend (object, DRV_SDSPI_GO_IDLE_STATE, 0x00);

            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                dObj->sdState = TASK_STATE_IDLE;
                /* R1 response byte should be 0x01 after CMD_GO_IDLE_STATE */
                if (dObj->cmdResponse.response1.byte != CMD_R1_END_BIT_SET)
                {
                    /* Assuming that the card is not present. */
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                }
                else
                {
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_IDLE_STATE;
                    cardStatus = DRV_SDSPI_IS_ATTACHED;
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->sdState = TASK_STATE_IDLE;
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_DETECT_CHK_FOR_DETCH:

            if (dObj->sdState == TASK_STATE_CARD_COMMAND)
            {
                cardStatus = DRV_SDSPI_IS_ATTACHED;
            }
            else
            {
                /* Here the default state of the card is attached */
                cardStatus = DRV_SDSPI_IS_ATTACHED;
                if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == true)
                {
                    /* #1657: record what the poll's first transfer follows,
                     * and start it with no command's flags, whatever ran
                     * last. */
                    dObj->cmdNoReply = false;
                    dObj->cmdR1Read = false;
                    dObj->cmdResyncFail = false;
                    dObj->detXferAccepted = false;
                    DRV_SPI_HandoverArm(dObj->spiDrvHandle);
                    dObj->sdState = TASK_STATE_CARD_STATUS;
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND;
                }
            }
            break;

        case DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND:

            /* Here the default state of the card is attached */
            cardStatus = DRV_SDSPI_IS_ATTACHED;

            /* CMD10: Read CID data structure */
            lDRV_SDSPI_CommandSend (object, DRV_SDSPI_SEND_CID, 0x00);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (lDRV_SDSPI_R1Executed(dObj->cmdResponse.response1.byte, (uint8_t)CMD_VALUE_SEND_CID))
                {
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FR_DETACH_RD_CID_DAT;
                }
                else
                {
                    lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'R');
                    dObj->sdState = TASK_STATE_IDLE;
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                    cardStatus = DRV_SDSPI_IS_DETACHED;
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                lDRV_SDSPI_DetectPollDone(dObj, lDRV_SDSPI_DetectCmdErrorKind(dObj));
                dObj->sdState = TASK_STATE_IDLE;
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                cardStatus = DRV_SDSPI_IS_DETACHED;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_DETECT_CHK_FR_DETACH_RD_CID_DAT:

            /* Here the default state of the card is attached */
            cardStatus = DRV_SDSPI_IS_ATTACHED;

            /* According to the simplified spec, section 7.2.6, the card will respond
               with a standard response token, followed by a data block of 16 bytes
               suffixed with a 16-bit CRC.
             */
            if (DRV_SDSPI_SPIRead(dObj, &gDrvSDSPITempCidData[object], DRV_SDSPI_CID_READ_SIZE) == true)
            {
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT;
            }
            else
            {
                lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');
                dObj->sdState = TASK_STATE_IDLE;
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                cardStatus = DRV_SDSPI_IS_DETACHED;
            }
            break;

        case DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT:

            /* Here the default state of the card is attached */
            cardStatus = DRV_SDSPI_IS_ATTACHED;

            xferStatus = lDRV_SDSPI_DataWaitStatus(dObj, "detect CID read");
            if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                dObj->sdState = TASK_STATE_IDLE;
                if (memcmp(dObj->pCidData, &gDrvSDSPITempCidData[object], DRV_SDSPI_CID_READ_SIZE - 1) == 0)
                {
                    lDRV_SDSPI_DetectPollDone(dObj, 0U);
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_DETCH;
                }
                else
                {
                    lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                    cardStatus = DRV_SDSPI_IS_DETACHED;
                }
            }
            else if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');
                dObj->sdState = TASK_STATE_IDLE;
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD;
                cardStatus = DRV_SDSPI_IS_DETACHED;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_CMD_DETECT_IDLE_STATE:

            break;
        default:
                 /* Nothing to do */
            break;
    }

    return cardStatus;
}

static void lDRV_SDSPI_MediaInitialize ( SYS_MODULE_OBJ object )
{
    /* Get the driver object */
    DRV_SDSPI_OBJ *dObj = ( DRV_SDSPI_OBJ* )&gDrvSDSPIObj[object];
    DRV_SDSPI_SPI_TRANSFER_STATUS xferStatus;

    /* Check what state we are in, to decide what to do */
    switch (dObj->mediaInitState)
    {
        case DRV_SDSPI_INIT_CHIP_DESELECT:

            dObj->discCapacity = 0;
            dObj->sdCardType = DRV_SDSPI_MODE_NORMAL;
            dObj->crcEnabled = false;
            /* Any init applies the current SD:PROTect, so a pending request
             * is satisfied (e.g. it was made while no card was attached). */
            dObj->reinitRequested = false;


            dObj->mediaInitState = DRV_SDSPI_INIT_RAMP_TIME;

            break;

        case DRV_SDSPI_INIT_RAMP_TIME:

            /* Send at least 74 clock pulses with chip select high */
            if (DRV_SDSPI_SPIWriteWithChipSelectDisabled(dObj, dObj->pClkPulseData,
                        MEDIA_INIT_ARRAY_SIZE) == true)
            {
                /* Check the status of completion in the next state */
                dObj->mediaInitState = DRV_SDSPI_INIT_CHIP_SELECT;
            }
            else
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            break;

        case DRV_SDSPI_INIT_CHIP_SELECT:
            xferStatus = lDRV_SDSPI_DataWaitStatus(dObj, "init ramp");
            if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                /* Re-enable Chip Select */
                (void) DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, dObj->chipSelectPin);
                /* This ensures the CMD0 is sent freshly after CS is asserted low,
                   minimizing risk of SPI clock pulse master/slave synchronization problems,
                   due to possible application noise on the SCK line.
                 */
                dObj->mediaInitState = DRV_SDSPI_INIT_RESET_SDCARD;
            }
            else if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                /* Re-enable Chip Select */
                (void) DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, dObj->chipSelectPin);
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_INIT_RESET_SDCARD:

            /* Send the command (CMD0) to software reset the device  */
            lDRV_SDSPI_CommandSend(object, DRV_SDSPI_GO_IDLE_STATE, 0x00);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (dObj->cmdResponse.response1.byte == CMD_R1_END_BIT_SET)
                {
                    dObj->mediaInitState = DRV_SDSPI_INIT_CHK_IFACE_CONDITION;
                }
                else
                {
                    dObj->mediaInitState = DRV_SDSPI_INIT_RAMP_TIME;
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_INIT_CHK_IFACE_CONDITION:

            /* Send CMD8 (SEND_IF_COND) to specify/request the SD card interface
               condition (ex: indicate what voltage the host runs at).
               0x000001AA --> VHS = 0001b = 2.7V to 3.6V.  The 0xAA LSB is the check
               pattern, and is arbitrary, but 0xAA is recommended (good blend of 0's
               and '1's). The SD card has to echo back the check pattern correctly
               however, in the R7 response. If the SD card doesn't support the
               operating voltage range of the host, then it may not respond. If it
               does support the range, it will respond with a type R7 response packet
               (6 bytes/48 bits). Additionally, if the SD card is MMC or SD card
               v1.x spec device, then it may respond with invalid command.  If it is
               a v2.0 spec SD card, then it is mandatory that the card respond to CMD8
             */
            lDRV_SDSPI_CommandSend(object, DRV_SDSPI_SEND_IF_COND, 0x1AA);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (((dObj->cmdResponse.response7.bytewise.argument.ocrRegister & 0xFFFU) == 0x1AAU)
                        && (0U == dObj->cmdResponse.response7.bitwise.bits.illegalCommand))
                {
                    dObj->sdHcHost = 1;
                }
                else
                {
                    dObj->sdHcHost = 0;
                }

                dObj->mediaInitState = DRV_SDSPI_INIT_READ_OCR_REGISTER;
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_READ_OCR_REGISTER:
            /*Send CMD58 (Read OCR [operating conditions register]). Response
             * type is R3, which has 5 bytes. Byte 4 = normal R1 response byte,
             * Bytes 3-0 are = OCR register value.
             */
            lDRV_SDSPI_CommandSend (object, DRV_SDSPI_READ_OCR, 0x00);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_SEND_APP_CMD;
                dObj->timerFlag = false;
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_INIT_SEND_APP_CMD:

            /* Send CMD55 (lets SD card know that the next command is application
               specific (going to be ACMD41)) */
            lDRV_SDSPI_CommandSend(object, DRV_SDSPI_APP_CMD, 0x00);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_SEND_ACMD41;
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;

                /* Stop the timer */
                (void) DRV_SDSPI_TimerStop (dObj);
                dObj->timerFlag = false;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_SEND_ACMD41:

            /* Send ACMD41.  This is to check if the SD card is finished booting
               up/ready for full frequency and all further commands.  Response is
               R3 type (6 bytes/48 bits, middle four bytes contain potentially useful
               data). */
            /* Note: When sending ACMD41, the HCS bit is bit 30, and must be = 1 to
               tell SD card the host supports SDHC
             */
            lDRV_SDSPI_CommandSend(object, DRV_SDSPI_SD_SEND_OP_COND, (uint32_t)dObj->sdHcHost << 30);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (dObj->cmdResponse.response1.byte == 0x00U)
                {
                    dObj->mediaInitState = DRV_SDSPI_INIT_READ_OCR;

                    /* Stop the timer */
                    (void) DRV_SDSPI_TimerStop (dObj);
                    dObj->timerFlag = false;
                }
                else
                {
                    if (dObj->timerFlag == false)
                    {
                        if (DRV_SDSPI_TimerStart(dObj, DRV_SDSPI_APP_CMD_RESP_TIMEOUT_IN_MS) == false)
                        {
                            dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
                            break;
                        }
                        dObj->timerFlag = true;
                    }

                    if (dObj->timerExpired == true)
                    {
                        dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
                        dObj->timerFlag = false;
                    }
                    else
                    {
                        dObj->mediaInitState = DRV_SDSPI_INIT_SEND_APP_CMD;
                    }
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                /* Stop the timer */
                (void) DRV_SDSPI_TimerStop (dObj);
                dObj->timerFlag = false;
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_READ_OCR:

            /* Now send CMD58(Read OCR register ). The OCR register contains
               important info we will want to know about the card (ex: standard
               capacity vs. SDHC).
             */
            lDRV_SDSPI_CommandSend(object, DRV_SDSPI_READ_OCR, 0x00);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                /* Now check the CCS bit (OCR bit 30) in the OCR register, which
                   is in our response packet. This will tell us if it is a SD high
                   capacity (SDHC) or standard capacity device. */
                /* Note: the HCS bit is only valid when the busy bit is also set
                   (indicating device ready).
                 */
                if ((dObj->cmdResponse.response7.bytewise.argument.ocrRegister & 0x40000000U) != 0U)
                {
                    dObj->sdCardType = DRV_SDSPI_MODE_HC;
                }
                else
                {
                    dObj->sdCardType = DRV_SDSPI_MODE_NORMAL;
                }

                /* Card initialization is complete, switch to normal operation */
                dObj->mediaInitState = DRV_SDSPI_INIT_INCR_CLK_SPD;
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_INCR_CLK_SPD:

            /* Basic initialization of media is now complete.  The card will now
               use push/pull outputs with fast drivers.  Therefore, we can now increase
               SPI speed to either the maximum of the micro-controller or maximum of
               media, whichever is slower.  MMC media is typically good for at least
               20Mbps SPI speeds. SD cards would typically operate at up to 25Mbps
               or higher SPI speeds.
             */
            /* #1262: take the bus BEFORE the dummy read, not after it. The read
             * selects the card, and the card keeps driving DataOut after CS
             * rises until it sees one more clock (SanDisk SD Card Product
             * Manual v2.2, section 5.23.4). Taken after the read, the lock left
             * a window in which a WiFi transfer could run against a card still
             * driving the shared MISO line. Held from here, the release that
             * ends this phase (DRV_SDSPI_SPIExclusiveAccess) clocks that byte.
             * Retried on the next pass if another client holds the bus. */
            if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == false)
            {
                break;
            }

            (void) DRV_SDSPI_SPISpeedSetup(dObj, dObj->sdcardSpeedHz, dObj->chipSelectPin);

            /* Do a dummy read to ensure that the receiver buffer is cleared */
            (void) DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 10);

            dObj->mediaInitState = DRV_SDSPI_INIT_INCR_CLK_SPD_STAT;

            break;

        case DRV_SDSPI_INIT_INCR_CLK_SPD_STAT:

            xferStatus = lDRV_SDSPI_DataWaitStatus(dObj, "init speed");
            if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                /* The bus is already held (INIT_INCR_CLK_SPD, #1262). */
                dObj->mediaInitState = DRV_SDSPI_INIT_READ_CSD;
            }
            else if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                /* #1262: give back the lock INIT_INCR_CLK_SPD took. The
                 * DRV_SDSPI_INIT_ERROR case below does not run now:
                 * DRV_SDSPI_TASK_MEDIA_INIT sees the error state and goes to
                 * the polling timer, so that release would come only with the
                 * next init attempt, and with no card there may be none.
                 * (That later release then finds the lock already free, as
                 * it does after an error in any state before this one.) */
                (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_INIT_READ_CSD:

            /* CMD9: Read CSD data structure */
            lDRV_SDSPI_CommandSend (object, DRV_SDSPI_SEND_CSD, 0x00);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (dObj->cmdResponse.response1.byte == 0x00U)
                {
                    dObj->mediaInitState = DRV_SDSPI_INIT_READ_CSD_DATA;
                }
                else
                {
                    dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_READ_CSD_DATA:

            /* According to the simplified spec, section 7.2.6, the card will respond
               with a standard response token, followed by a data block of 16 bytes
               suffixed with a 16-bit CRC.
             */
            if (DRV_SDSPI_SPIRead(dObj, dObj->pCsdData, DRV_SDSPI_CSD_READ_SIZE) == true)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_PROCESS_CSD;
            }
            else
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }

            break;

        case DRV_SDSPI_INIT_PROCESS_CSD:

            xferStatus = lDRV_SDSPI_DataWaitStatus(dObj, "init CSD read");
            if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                dObj->discCapacity = lDRV_SDSPI_ProcessCSD(dObj->pCsdData);
                dObj->mediaInitState = DRV_SDSPI_INIT_READ_CID;
            }
            else if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_READ_CID:

            /* CMD10: Read CID data structure */
            lDRV_SDSPI_CommandSend (object, DRV_SDSPI_SEND_CID, 0x00);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (dObj->cmdResponse.response1.byte == 0x00U)
                {
                    dObj->mediaInitState = DRV_SDSPI_INIT_READ_CID_DATA;
                }
                else
                {
                    dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_READ_CID_DATA:

            /* According to the simplified spec, section 7.2.6, the card will respond
               with a standard response token, followed by a data block of 16 bytes
               suffixed with a 16-bit CRC.
             */
            if (DRV_SDSPI_SPIRead(dObj, dObj->pCidData, DRV_SDSPI_CID_READ_SIZE) == true)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_PROCESS_CID;
            }
            else
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }

            break;

        case DRV_SDSPI_INIT_PROCESS_CID:

            xferStatus = lDRV_SDSPI_DataWaitStatus(dObj, "init CID read");
            if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                 (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
                dObj->mediaInitState = DRV_SDSPI_INIT_TURN_ON_CRC;
            }
            else if (xferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_INIT_TURN_ON_CRC:

            /* #1217: SD:PROTect 0 leaves checking off. CMD0 already turned it
             * off, and crcEnabled was cleared at INIT_CHIP_DESELECT. */
            if (dObj->crcRequested == false)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_SET_BLOCKLEN;
                break;
            }

            /* #1217: with CRC on, a block the card captured from bus traffic
             * fails its check and is not programmed. CMD0 turns checking back
             * off, and every CMD0 is followed by this state before any write. */
            lDRV_SDSPI_CommandSend (object, DRV_SDSPI_CRC_ON_OFF, 0x01);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (dObj->cmdResponse.response1.byte == 0x00U)
                {
                    dObj->crcEnabled = true;
                    dObj->mediaInitState = DRV_SDSPI_INIT_SET_BLOCKLEN;
                }
                else
                {
                    /* Fail closed. SD:PROTect 1 asked for a card that rejects
                     * a corrupted block; this one cannot, so mounting it would
                     * silently give fast-mode protection instead. It is
                     * reported as an unusable card and never mounted; the
                     * detect FSM retries init about once a second, as for any
                     * card that fails. SD:PROTect 0 mounts it. */
                    /* Static string: LOG_E_ONCE drops arguments (Logger.h),
                     * and this path repeats about once a second. */
                    LOG_E_ONCE(LOG_ONCE_SD_CMD59_REJECTED, "SD: card rejected CRC enable (CMD59); not mounted, cannot protect it (#1217)");
                    dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_SET_BLOCKLEN:

            /* Now set the block length to media sector size. It
               should be already set to this. */
            lDRV_SDSPI_CommandSend(object, DRV_SDSPI_SET_BLOCKLEN, DRV_SDSPI_MEDIA_BLOCK_SIZE);

            /* Change from this state only on completion of command execution */
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_SD_INIT_DONE;
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->mediaInitState = DRV_SDSPI_INIT_ERROR;
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_INIT_SD_INIT_DONE:
            /* Coming for the first time */
            dObj->mediaInitState = DRV_SDSPI_INIT_CHIP_DESELECT;
            break;

        case DRV_SDSPI_INIT_ERROR:
             (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
            dObj->mediaInitState = DRV_SDSPI_INIT_CHIP_DESELECT;
            break;

        default:
                /* Nothing to do */
            break;
    }
}


static void lDRV_SDSPI_AttachDetachTasks
(
    SYS_MODULE_OBJ object
)
{
    DRV_SDSPI_OBJ* dObj;

    /* Get the driver object */
    dObj = (DRV_SDSPI_OBJ*)&gDrvSDSPIObj[object];

    /* Block other clients/threads from accessing the SD Card */
    if (OSAL_MUTEX_Lock(&dObj->transferMutex, OSAL_WAIT_FOREVER ) != OSAL_RESULT_SUCCESS)
    {
        return;
    }

    switch ( dObj->taskState )
    {
        case DRV_SDSPI_TASK_OPEN_SPI:
            /* Open the SPI driver */
            dObj->spiDrvHandle = DRV_SPI_Open((uint16_t)dObj->spiDrvIndex, DRV_IO_INTENT_READWRITE);
            if (dObj->spiDrvHandle != DRV_HANDLE_INVALID)
            {
                /* Register a callback with the SPI driver */
                DRV_SPI_TransferEventHandlerSet(dObj->spiDrvHandle, DRV_SDSPI_SPIDriverEventHandler, (uintptr_t)dObj);

                dObj->taskState = DRV_SDSPI_TASK_START_POLLING_TIMER;
            }
            break;
        case DRV_SDSPI_TASK_START_POLLING_TIMER:
        {
            /* #589 P1: stretch the poll interval once the slot has been
               empty for a while; every poll costs the shared bus a CMD
               exchange that interrupts the WiFi module's traffic. */
            uint32_t pollMs = dObj->pollingIntervalMs;
            if (dObj->detachedPollCount >= DRV_SDSPI_DETECT_BACKOFF_AFTER_POLLS)
            {
                pollMs = DRV_SDSPI_DETECT_BACKOFF_INTERVAL_MS;
                LOG_D_ONCE(LOG_ONCE_BIT_SD_BACKOFF, "SDSPI detect-poll backoff engaged");
            }
            if (DRV_SDSPI_CardDetectPollingTimerStart(dObj, pollMs) == true)
            {
                dObj->taskState = DRV_SDSPI_TASK_WAIT_POLLING_TIMER_EXPIRE;
            }
            break;
        }

        case DRV_SDSPI_TASK_WAIT_POLLING_TIMER_EXPIRE:
        {
            /* #756: a FORCED expiry (DRV_SDSPI_DetectPollExpireNow, called
             * from whichever task dispatched an SCPI command) is honoured
             * here alongside the cadence timer's own expiry. This is the one
             * state that decides to leave the wait, and -- the load-bearing
             * part -- this switch runs holding dObj->transferMutex, the same
             * lock the ARM path (TASK_START_POLLING_TIMER ->
             * DRV_SDSPI_CardDetectPollingTimerStart) already runs under. Both
             * halves of what used to be a cross-context sequence (cancel the
             * in-flight timer, then release the FSM) therefore happen inside
             * that lock, mutually excluded from the arm. The old code's
             * destroy ran OUTSIDE it, on the calling SCPI task, which is
             * exactly why it raced. See the comment above
             * DRV_SDSPI_DetectPollExpireNow for the race this replaces.
             *
             * detectForceReq is read ONCE and exactly that value is
             * acknowledged: a request published between the read and the ack
             * leaves req != ack, so it is served on the next pass rather than
             * being swallowed. Erring toward one extra poll is the safe
             * direction, and the rate limiter in the publisher bounds it. */
            const uint32_t forceReq = dObj->detectForceReq;
            const bool forced = (forceReq != dObj->detectForceAck);

            /* #1337: no poll while an aborted transfer is pending: its submits
             * would be refused and the refusals read as a removed card. Leave
             * BEFORE consuming anything: the forced request stays unacked and
             * the cadence timer stays armed (or its expiry stays latched), so
             * whichever is due runs on the first pass after the transfer
             * lands. Consuming the force here -- destroying the timer and
             * acking -- and only then refusing left NOTHING to poll once it
             * landed, and detection stopped for good (#1424 audit r1: a
             * forced poll never sets cardPollingTimerExpired). */
            if (DRV_SDSPI_AbortedXferPending(dObj))
            {
                break;
            }

            if (forced)
            {
                /* Cancel the cadence timer still in flight. NOT optional:
                 * SYS_TIME_MAX_TIMERS is 5, this driver is the only SYS_TIME
                 * client in the firmware, and media init can have 4 armed at
                 * once -- one spare slot. An un-cancelled poll timer occupies
                 * that spare straight through TASK_CHECK_DEVICE and
                 * TASK_MEDIA_INIT, and a failed DRV_SDSPI_TimerStart during
                 * the ACMD41 wait sets DRV_SDSPI_INIT_ERROR, i.e. the card
                 * fails to initialise -- the opposite of what #756 wants. It
                 * would also fire later and force one unintended extra poll.
                 *
                 * Destroying an already-expired/self-destroyed handle is a
                 * safe no-op: SYS_TIME_TimerDestroy's token+inUse check
                 * rejects it (sys_time.c SYS_TIME_GetTimerObject). The handle
                 * is then invalidated so that a stale value cannot alias a
                 * live timer after SYS_TIME's 16-bit token wraps.
                 *
                 * Lock-order note: SYS_TIME_TimerDestroy takes the SYS_TIME
                 * mutex with OSAL_WAIT_FOREVER (SYS_TIME_ResourceLock), and
                 * this switch runs holding dObj->transferMutex. That
                 * transferMutex -> timerMutex nesting is already the stock
                 * driver's -- TASK_MEDIA_INIT -> lDRV_SDSPI_MediaInitialize ->
                 * DRV_SDSPI_CmdResponseTimerStart takes the same mutex from
                 * inside this same switch -- and nothing in SYS_TIME ever
                 * takes transferMutex, so the order cannot invert. */
                (void) SYS_TIME_TimerDestroy(dObj->cardPollingTmrHandle);
                dObj->cardPollingTmrHandle = SYS_TIME_HANDLE_INVALID;
                dObj->detectForceAck = forceReq;
            }

            if (forced || (dObj->cardPollingTimerExpired == true))
            {
                dObj->cardPollingTimerExpired = false;
                /* #605 (shape per Qodo #606): count the poll HERE - exactly
                 * once per timer expiry by construction. CHECK_DEVICE can't
                 * count reliably: it spins at task rate while sdState != IDLE,
                 * and the detect verdict emerges from a multi-pass async
                 * sequence, so no single CHECK_DEVICE pass is "the poll".
                 *
                 * #756: under a critical section because this is a
                 * read-modify-write and DRV_SDSPI_DetectPollKick's `= 0` runs
                 * on an SCPI task -- the USB one at priority 7, which preempts
                 * this task (priority 5) at any instruction. Without it a kick
                 * landing mid-increment is discarded, and the backoff the kick
                 * exists to clear stays engaged: the FSM re-arms at 5000 ms
                 * instead of 1000 ms, which is precisely the staleness #756 is
                 * about. O(1), nothing that can block (mcu-hygiene 3 and 7). */
                {
                    OSAL_CRITSECT_DATA_TYPE pollCountCrit =
                        OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
                    if (dObj->detachedPollCount < 0xFFFFU)
                    {
                        dObj->detachedPollCount++;
                    }
                    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, pollCountCrit);
                }
                dObj->taskState = DRV_SDSPI_TASK_CHECK_DEVICE;
            }
            break;
        }

        case DRV_SDSPI_TASK_CHECK_DEVICE:
            /* #1422: a FAILNext 3 drop is held. Send no detect command and
             * touch no bus until the hold ends: go straight back to the poll
             * timer, so the lock this state releases below is never released
             * without having been taken. */
            if (dObj->detachHoldActive)
            {
                if ((SYS_TIME_Counter64Get() - dObj->detachHoldStart) <
                        (uint64_t)SYS_TIME_MSToCount(dObj->detachHoldMs))
                {
                    dObj->taskState = DRV_SDSPI_TASK_START_POLLING_TIMER;
                    break;
                }
                dObj->detachHoldActive = false;
            }
            /* Check for device attach */

            dObj->isAttached = (DRV_SDSPI_ATTACH)lDRV_SDSPI_MediaCommandDetect (object);
            /* #589 P1 / #605: pin the backoff counter to 0 whenever the
             * current verdict is ATTACHED - on every pass, spin or fresh
             * (the async detect sequence can deliver its verdict on a spin
             * pass; resets are idempotent, so over-resetting is harmless and
             * an attached card keeps the stock 1 s removal-detection cadence).
             * The increment lives in WAIT_POLLING_TIMER_EXPIRE. */
            if (dObj->isAttached == DRV_SDSPI_IS_ATTACHED)
            {
                dObj->detachedPollCount = 0U;
            }
            /* #1217: SD:PROTect changed. Report one detach, so the next poll
             * re-initializes the card exactly as a reinsertion would, and the
             * new CRC mode is applied at DRV_SDSPI_INIT_TURN_ON_CRC.
             *
             * Only while the driver is quiet: no command in progress and none
             * queued. The detach path below frees every buffer object, and
             * CMD_DETECT_CHK_FOR_DETCH reports ATTACHED during a card command
             * precisely so detection never pulls a live request; forcing the
             * verdict there would free the buffer BufferIOTasks is still
             * working on. A request made during I/O waits for the next quiet
             * poll (DRV_SDSPI_CrcModePending says so meanwhile). */
            if ((dObj->reinitRequested == true) &&
                    (dObj->sdState == TASK_STATE_IDLE) &&
                    (dObj->bufferObjList == 0U) &&
                    (dObj->isAttached == DRV_SDSPI_IS_ATTACHED) &&
                    (dObj->isAttachedLastStatus == DRV_SDSPI_IS_ATTACHED))
            {
                dObj->reinitRequested = false;
                dObj->isAttached = DRV_SDSPI_IS_DETACHED;
            }
            /* #1422: SYST:STOR:SD:FAILNext 3. The same drop as #1217's above,
             * under the same quiet-driver condition and for the same reason,
             * then held detached (see the top of this state). */
            if ((dObj->detachRequested == true) &&
                    (dObj->sdState == TASK_STATE_IDLE) &&
                    (dObj->bufferObjList == 0U) &&
                    (dObj->isAttached == DRV_SDSPI_IS_ATTACHED) &&
                    (dObj->isAttachedLastStatus == DRV_SDSPI_IS_ATTACHED))
            {
                dObj->detachRequested = false;
                dObj->isAttached = DRV_SDSPI_IS_DETACHED;
                dObj->detachHoldStart = SYS_TIME_Counter64Get();
                dObj->detachHoldActive = true;
                LOG_E("[SD] TEST HOOK SYST:STOR:SD:FAILNext 3 - card dropped for %lu ms. NOT a card fault.",
                      (unsigned long)dObj->detachHoldMs);
            }
            if (dObj->isAttachedLastStatus != dObj->isAttached)
            {
                dObj->isAttachedLastStatus = dObj->isAttached;
                /* We should call a function on device attach and detach */
                if (DRV_SDSPI_IS_ATTACHED == dObj->isAttached)
                {
                    /* An SD card seems to be present. Initiate a full card initialization. */
                    dObj->taskState = DRV_SDSPI_TASK_MEDIA_INIT;
                }
                else
                {
                    dObj->taskState = DRV_SDSPI_TASK_START_POLLING_TIMER;
                    dObj->mediaState = SYS_MEDIA_DETACHED;
                    lDRV_SDSPI_RemoveBufferObjects (dObj);
                    /* SD Card seems to have been removed, check for attach */
                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_START_INIT;
                }
                (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
            }
            else if (dObj->sdState == TASK_STATE_IDLE)
            {
                (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
                dObj->taskState = DRV_SDSPI_TASK_START_POLLING_TIMER;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_TASK_MEDIA_INIT:
            /* Update the card details to the internal data structure */
            lDRV_SDSPI_MediaInitialize (object);

            /* Once the initialization is complete, move to the next stage */
            if (dObj->mediaInitState == DRV_SDSPI_INIT_SD_INIT_DONE)
            {
                /* Check and update the card's write protected status */
                lDRV_SDSPI_CheckWriteProtectStatus (dObj);

                /* Update the Media Geometry structure */
                lDRV_SDSPI_UpdateGeometry (dObj);

                /* State that the device is attached. */
                dObj->mediaState = SYS_MEDIA_ATTACHED;
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_DETCH;
                dObj->taskState = DRV_SDSPI_TASK_START_POLLING_TIMER;
            }
            else if (dObj->mediaInitState == DRV_SDSPI_INIT_ERROR)
            {
                /* #1706: give back the bus lock DRV_SDSPI_INIT_INCR_CLK_SPD
                 * took, whichever state failed. DRV_SDSPI_INIT_ERROR's own
                 * release runs only with the next init attempt, and while an
                 * aborted transfer is pending, or with no card, there may be
                 * none: every WiFi transfer is refused until then. A failure
                 * before the lock was taken, or after a state that already
                 * released it (#1262), finds it free, as INIT_ERROR does. */
                (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);
                /* The SD card is probably removed. Go back and check for card insertion. */
                dObj->isAttachedLastStatus = DRV_SDSPI_IS_DETACHED;
                dObj->isAttached = DRV_SDSPI_IS_DETACHED;
                dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_START_INIT;
                dObj->taskState = DRV_SDSPI_TASK_START_POLLING_TIMER;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_TASK_IDLE:
        default:
                 /* Nothing to do */
            break;
    }

    /* Release the Mutex to allow other clients/threads to access the SD Card */
     (void) OSAL_MUTEX_Unlock(&dObj->transferMutex);
}

static void lDRV_SDSPI_BufferIOTasks
(
    SYS_MODULE_OBJ object
)
{
    DRV_SDSPI_OBJ*              dObj;
    DRV_SDSPI_CLIENT_OBJ*       clientObj;
    DRV_SDSPI_BUFFER_OBJ*       currentBufObj;
    DRV_SDSPI_EVENT             evtStatus = DRV_SDSPI_EVENT_COMMAND_COMPLETE;

    /* Get the driver object */
    dObj = (DRV_SDSPI_OBJ*)&gDrvSDSPIObj[object];

    if (OSAL_MUTEX_Lock(&dObj->transferMutex, OSAL_WAIT_FOREVER) != OSAL_RESULT_SUCCESS)
    {
        SYS_ASSERT(false, "SDSPI Driver: OSAL_MUTEX_Lock failed");
    }

    currentBufObj = lDRV_SDSPI_BufferListGet(dObj);

    /* #1217 (audit on PR #1237): DRV_SDSPI_ReleaseBus resets sdState and
     * restarts detection without touching taskBufferIOState, and the detect
     * FSM can then free the request this FSM was in the middle of. A request
     * state with no request goes back to waiting for one; ReleaseBus already
     * dropped the lock and CS. The command FSM goes back to framing too: a
     * frame of the freed request left in pCmdResp would otherwise go out under
     * the next caller's command. */
    if ((currentBufObj == NULL) &&
            (dObj->taskBufferIOState != DRV_SDSPI_BUFFER_IO_CHECK_DEVICE) &&
            (dObj->taskBufferIOState != DRV_SDSPI_TASK_PROCESS_QUEUE))
    {
        if (dObj->timerFlag == true)
        {
            (void) DRV_SDSPI_TimerStop(dObj);
            dObj->timerFlag = false;
        }
        SYS_PORT_PinSet(dObj->chipSelectPin);
        dObj->cmdState = DRV_SDSPI_CMD_FRAME_PACKET;
        dObj->taskBufferIOState = DRV_SDSPI_BUFFER_IO_CHECK_DEVICE;
    }

    /* Check what state we are in, to decide what to do */
    switch (dObj->taskBufferIOState)
    {
        case DRV_SDSPI_BUFFER_IO_CHECK_DEVICE:
            if (dObj->mediaState != SYS_MEDIA_ATTACHED)
            {
                break;
            }

            /* Process reads/writes only if the media is present.
             * Intentional fallthrough.
             */

        case DRV_SDSPI_TASK_PROCESS_QUEUE:

            if (dObj->sdState != TASK_STATE_IDLE)
            {
                break;
            }

            /* Get the first in element from the queue */
            currentBufObj = lDRV_SDSPI_BufferListGet(dObj);
            if (currentBufObj == NULL)
            {
                /* If there are no read queued, check for device attach/detach */
                dObj->taskBufferIOState = DRV_SDSPI_BUFFER_IO_CHECK_DEVICE;
                break;
            }

            /* #1337: refused at once, without taking the bus or submitting
             * anything: a terminal status, so the caller's wait (diskio's
             * disk_checkCommandStatus) ends. */
            if (lDRV_SDSPI_RequestRefused(dObj, currentBufObj))
            {
                dObj->abortRefused++;
                currentBufObj->status = DRV_SDSPI_COMMAND_ERROR_UNKNOWN;
                clientObj = &((DRV_SDSPI_CLIENT_OBJ *)dObj->clientObjPool)[currentBufObj->clientHandle & DRV_SDSPI_INDEX_MASK];
                if (clientObj->eventHandler != NULL)
                {
                    clientObj->eventHandler((SYS_MEDIA_BLOCK_EVENT)DRV_SDSPI_EVENT_COMMAND_ERROR,
                            (DRV_SDSPI_COMMAND_HANDLE)currentBufObj->commandHandle, clientObj->context);
                }
                lDRV_SDSPI_RemoveBufferObjFromList(dObj);
                dObj->taskBufferIOState = DRV_SDSPI_BUFFER_IO_CHECK_DEVICE;
                break;
            }

            if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == false)
            {
                break;
            }

            /* #1255: an SPI-mode transaction must keep CS asserted from the
             * command through the response and data (SanDisk SD Card Product
             * Manual v2.2, 80-13-00169, section 3.3; only the busy period is
             * exempt). DRV_SPI otherwise raises CS after every transfer, which
             * put CS high between the CRC and the data-response token. Held
             * until this request releases the bus (DRV_SDSPI_SPIExclusiveAccess).
             *
             * Not while an earlier request's transfer is still queued in
             * DRV_SPI (a watchdog-abandoned transfer and whatever queued behind
             * it): the hold is client-wide, so those would run under it and
             * keep CS low after they finish, across any WINC transfer queued
             * between them. Such a request keeps the per-transfer CS of
             * before. Only this task submits SD transfers, so none can be
             * added between the check and the hold. */
            if (DRV_SPI_ClientHasPending(dObj->spiDrvHandle))
            {
                dObj->csHoldSkips++;
            }
            else
            {
                DRV_SPI_ChipSelectHold(dObj->spiDrvHandle, true);
                dObj->csHeld = true;
            }

            dObj->sdState = TASK_STATE_CARD_COMMAND;

            currentBufObj->status = DRV_SDSPI_COMMAND_IN_PROGRESS;
            dObj->writeInDoubtRetries = 0U;
            dObj->ioAbortCause = DRV_SDSPI_ABORT_NONE;
            dObj->cmd25BlocksDone = 0U;

            if (dObj->sdCardType == DRV_SDSPI_MODE_NORMAL)
            {
                currentBufObj->blockStart <<= 9;
            }

            /* Navigate to different cases based on read/write flags */
            if (currentBufObj->opType == DRV_SDSPI_OPERATION_TYPE_READ)
            {
                if (currentBufObj->nBlocks == 1U)
                {
                    currentBufObj->command = (uint8_t)DRV_SDSPI_READ_SINGLE_BLOCK;
                }
                else
                {
                    currentBufObj->command = (uint8_t)DRV_SDSPI_READ_MULTI_BLOCK;
                }

                dObj->taskBufferIOState = DRV_SDSPI_TASK_PROCESS_READ;
            }
            else
            {
                /* #1217: with CRC on, every block goes out as its own CMD24.
                 * A CRC-rejected block inside a CMD25 left the bench SanDisk
                 * card unresponsive, CMD0 included, until power-cycled, whatever
                 * ended the write (stop token, CMD12); inside a CMD24 the card
                 * rejects it and carries on. Costs about two thirds of the
                 * write throughput, which is why SD:PROTect 0 exists. */
                if ((currentBufObj->nBlocks == 1U) || (dObj->crcEnabled == true))
                {
                    currentBufObj->command = (uint8_t)DRV_SDSPI_WRITE_SINGLE_BLOCK;
                }
                else
                {
                    currentBufObj->command = (uint8_t)DRV_SDSPI_WRITE_MULTI_BLOCK;
                }

                dObj->taskBufferIOState = DRV_SDSPI_TASK_PROCESS_WRITE;
            }
            break;

        case DRV_SDSPI_TASK_PROCESS_READ:

            /* Note: lDRV_SDSPI_CommandSend() sends 8 SPI clock cycles after
               getting the response. This meets the NAC Min timing parameter, so
               we don't need additional clocking here.
             */
            lDRV_SDSPI_CommandSend (object, (DRV_SDSPI_COMMANDS)currentBufObj->command, currentBufObj->blockStart);
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (lDRV_SDSPI_R1Executed(dObj->cmdResponse.response1.byte,
                        (uint8_t)gDrvSDSPICmdTable[currentBufObj->command].commandCode))
                {
                    dObj->timerFlag = false;
                    /* #1799: the command FSM clocks one byte after R1
                     * (DRV_SDSPI_SEND_8_CLOCKS) into pCmdResp[0] and does not
                     * look at it. A card may send the start token right there,
                     * and the token wait would then take a later 0xFE in the
                     * data for it and return a shifted block as good. Nothing
                     * writes pCmdResp between that read and here. */
                    dObj->taskBufferIOState = (dObj->pCmdResp[0] == DRV_SDSPI_DATA_START_TOKEN) ?
                            DRV_SDSPI_TASK_READ_DATA : DRV_SDSPI_TASK_RD_SRT_TKN;
                }
                else
                {
                    /* Perhaps the card isn't initialized or present */
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_TASK_SPI_STATUS:

            if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE)
            {
                /* #567: transfer done — disarm the bus-completion watchdog. */
                if (dObj->spiXferTimerFlag == true)
                {
                    (void) DRV_SDSPI_SpiXferTimerStop(dObj);
                    dObj->spiXferTimerFlag = false;
                }
                dObj->taskBufferIOState = dObj->nextTaskState;
            }
            else if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR)
            {
                if (dObj->spiXferTimerFlag == true)
                {
                    (void) DRV_SDSPI_SpiXferTimerStop(dObj);
                    dObj->spiXferTimerFlag = false;
                }
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_XFER);
            }
            else
            {
                /* #567: spiTransferStatus is written only by the DMA completion
                 * callback (DRV_SDSPI_SPIDriverEventHandler). If that event is
                 * lost (observed under SD write load) this wait used to spin
                 * forever holding the SPI0 exclusive lock — the root cause of
                 * the read-0 / no-file / no-SD wedge that only a power-cycle
                 * cleared. Arm a hard timeout; on expiry force ERROR and route
                 * to READ_WRITE_ABORT, which releases the exclusive lock and
                 * lets the manager FSM recover without a power-cycle. */
                if (dObj->spiXferTimerFlag == false)
                {
                    if (DRV_SDSPI_SpiXferTimerStart(dObj, DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS) == false)
                    {
                        DRV_SDSPI_AbortedXferRecord(dObj);
                        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
                        lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_TIMER);
                        break;
                    }
                    dObj->spiXferTimerFlag = true;
                }
                else if (dObj->spiXferTimerExpired == true)
                {
                    dObj->spiXferTimerFlag = false;
                    DRV_SDSPI_AbortedXferRecord(dObj);
                    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
                    lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_XFER_TIMEOUT);
                }
                else
                {
                    /* Still waiting, timer running. Nothing to do. */
                }
            }
            break;

        case DRV_SDSPI_TASK_RD_SRT_TKN:

            if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_RD_SRT_TKN_STATUS;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                dObj->timerFlag = false;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
            }
            break;

        case DRV_SDSPI_TASK_RD_SRT_TKN_STATUS:

            /* In this case, we have already issued the READ_MULTI_BLOCK command
               to the media, and we need to keep polling the media until it sends
               us the data start token byte. This could typically take a
               couple of milliseconds, up to a maximum of 100ms.
               */
            if (dObj->pCmdResp[0] == DRV_SDSPI_DATA_START_TOKEN)
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_DATA;
                /* Received the start token. Stop the timer */
                (void) DRV_SDSPI_TimerStop(dObj);
                dObj->timerFlag = false;
            }
            else
            {
                if (dObj->timerFlag == false)
                {
                    /* Kick start a timer with 100ms as the timeout value.
                     * If the start token is not received when the timer
                     * fires then fail the operation. */
                    if (DRV_SDSPI_TimerStart(dObj, DRV_SDSPI_READ_TIMEOUT_IN_MS) == false)
                    {
                        dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
                        break;
                    }
                    dObj->timerFlag = true;
                }

                if (dObj->timerExpired == true)
                {
                    dObj->timerFlag = false;
                    /* Abort the read operation as the card has failed to send the start token. */
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
                }
                else
                {
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_RD_SRT_TKN;
                }
            }
            break;

        case DRV_SDSPI_TASK_READ_DATA:

            if (DRV_SDSPI_SPIRead(dObj, currentBufObj->buffer, DRV_SDSPI_MEDIA_BLOCK_SIZE) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_READ_CRC_BYTES;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
            }
            break;

        case DRV_SDSPI_TASK_READ_CRC_BYTES:

            /* Read 2 bytes of CRC data. In SPI mode of operation the CRC
             * data is ignored. */
            if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 2) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_READ_COMPLETE_CHECK;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
            }
            break;

        case DRV_SDSPI_TASK_READ_COMPLETE_CHECK:

            if (currentBufObj->command == (uint8_t)DRV_SDSPI_READ_MULTI_BLOCK)
            {
                currentBufObj->nBlocks--;
                if (currentBufObj->nBlocks == 0U)
                {
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_STOP_TRANSMISSION;
                }
                else
                {
                    currentBufObj->buffer += DRV_SDSPI_MEDIA_BLOCK_SIZE;
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_RD_SRT_TKN;
                }
            }
            else
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SEND_DUMMY_CLOCK_PULSES;
            }
            break;

        case DRV_SDSPI_TASK_SEND_DUMMY_CLOCK_PULSES:

            /* Send 8 clock pulses */
            if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_PROCESS_NEXT;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
            }
            break;

        case DRV_SDSPI_TASK_READ_STOP_TRANSMISSION:

            lDRV_SDSPI_CommandSend (object, DRV_SDSPI_STOP_TRANSMISSION, 0);
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SEND_DUMMY_CLOCK_PULSES;
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_READ_WRITE_ABORT;
            }
            else
            {
                /* Nothing to do */
            }
            break;

        case DRV_SDSPI_TASK_PROCESS_WRITE:

            /* Send the write single or write multi command, with the LBA or byte
               address (depending upon SDHC or standard capacity card) */
            lDRV_SDSPI_CommandSend (object, (DRV_SDSPI_COMMANDS)currentBufObj->command, currentBufObj->blockStart);
            if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_IS_COMPLETE)
            {
                if (lDRV_SDSPI_R1Executed(dObj->cmdResponse.response1.byte,
                        (uint8_t)gDrvSDSPICmdTable[currentBufObj->command].commandCode))
                {
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_WRITE_START_TOKEN;
                }
                else
                {
                    /* #1657: keep the R1 for the re-send log and the ring. */
                    dObj->ioAbortR1 = dObj->cmdResponse.response1.byte;
                    OSAL_CRITSECT_DATA_TYPE wrCrit = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
                    dObj->wrR1Ring[dObj->wrR1Seq % DRV_SDSPI_DETECT_RING_LEN] = dObj->ioAbortR1;
                    dObj->wrR1Seq++;
                    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, wrCrit);
                    lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_R1);
                }
            }
            else if (dObj->cmdState == DRV_SDSPI_CMD_EXEC_ERROR)
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_CMD);
            }
            else
            {
                /* Nothing to do */
            }

            break;

        case DRV_SDSPI_TASK_WRITE_START_TOKEN:

            if (currentBufObj->command == (uint8_t)DRV_SDSPI_WRITE_MULTI_BLOCK)
            {
                dObj->pCmdResp[0] = DRV_SDSPI_DATA_START_MULTI_BLOCK_TOKEN;
            }
            else
            {
                dObj->pCmdResp[0] = DRV_SDSPI_DATA_START_TOKEN;
            }

            if (DRV_SDSPI_SPIWrite(dObj, dObj->pCmdResp, 1) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_WRITE_DATA;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_ADD);
            }
            break;


        case DRV_SDSPI_TASK_WRITE_DATA:

            /* #1235 r7: per write, BEFORE the payload is armed, so a refused
             * submission cannot leave the previous block's CRC16 behind. */
            dObj->writeBlockCrc16 = DRV_SDSPI_CRC16_UNSET;
            if (DRV_SDSPI_SPIWrite(dObj, currentBufObj->buffer, 512) == true)
            {
                /* #1217: the block's CRC16, computed from the very bytes now
                 * being sent, WHILE the DMA sends them: it is first needed in
                 * DRV_SDSPI_TASK_WRITE_CRC_BYTES, after this transfer
                 * completes. Computing it before queuing the write added it
                 * serially to every block -- measured ~9% SD write throughput.
                 * Both the CPU and the DMA only READ the buffer here, so
                 * overlapping them is safe. buffer advances per block, so this
                 * covers CMD25 too. */
                dObj->writeBlockCrc16 = DRV_SDSPI_Crc16(currentBufObj->buffer, DRV_SDSPI_MEDIA_BLOCK_SIZE);
                dObj->nextTaskState = DRV_SDSPI_TASK_WRITE_CRC_BYTES;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_ADD);
            }
            break;


        case DRV_SDSPI_TASK_WRITE_CRC_BYTES:

            /* #1235 r6: entered only after the 512-byte payload transfer's
             * completion was observed: the card holds the whole payload. */
            dObj->writeInDoubtPayloadClocked = true;
            /* Send the block's CRC16, high byte first. pCmdResp is coherent. */
            dObj->pCmdResp[0] = (uint8_t)(dObj->writeBlockCrc16 >> 8);
            dObj->pCmdResp[1] = (uint8_t)(dObj->writeBlockCrc16 & 0xFFU);
            if (DRV_SDSPI_SPIWrite(dObj, dObj->pCmdResp, 2) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_WRITE_READ_RESP_TOKEN;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_ADD);
            }
            break;

        case DRV_SDSPI_TASK_WRITE_READ_RESP_TOKEN:

            /* #1235 r5: entered only after the CRC transfer COMPLETED, so the
             * card has the whole block, payload and CRC. A token it answers
             * with from here on is this write's own response. */
            dObj->writeInDoubtBlockSent = true;
            if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp , 1) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_WRITE_RESP_TOKEN_STATUS;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_ADD);
            }
            break;

        case DRV_SDSPI_TASK_WRITE_RESP_TOKEN_STATUS:

            /* Read response token byte from media, mask out top three
             * don't care bits, and check if there was an error */
            if ((dObj->pCmdResp[0] & DRV_SDSPI_WRITE_RESPONSE_TOKEN_MASK) != DRV_SDSPI_DATA_ACCEPTED)
            {
                /* Something went wrong. writeInDoubt stays set, and
                 * READ_WRITE_ABORT resyncs and re-sends the request a bounded
                 * number of times. A token the card did produce, a CRC error
                 * (0x0B) or write error (0x0D), is a reject; anything else
                 * means the token was lost. A CMD25's resync ends with the
                 * CMD12 that a rejected CMD25 needs. */
                const uint8_t token = dObj->pCmdResp[0] & DRV_SDSPI_WRITE_RESPONSE_TOKEN_MASK;
                const bool reject = (token == 0x0BU) || (token == 0x0DU);
                lDRV_SDSPI_IoAbort(dObj, reject ? DRV_SDSPI_ABORT_REJECT : DRV_SDSPI_ABORT_TOKEN);
            }
            else
            {
                dObj->taskBufferIOState = DRV_SDSPI_TASK_WR_CHK_BSY;
                dObj->timerFlag = false;
            }
            break;

        case DRV_SDSPI_TASK_WR_CHK_BSY:

            /* The media will now send busy token (0x00) bytes until it is
             * internally ready again (after the block is successfully
             * written and the card is ready to accept a new block). */
            if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_WR_CHK_BSY_STAT;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_ADD);
            }
            break;

        case DRV_SDSPI_TASK_WR_CHK_BSY_STAT:

            if (dObj->pCmdResp[0] == 0x00U)
            {
                /* The media is still busy writing data. Kick start a timer
                 * with 250ms as the timeout value. If the card is still
                 * busy at the end of the timeout then abort the operation.
                 * */
                if (dObj->timerFlag == false)
                {
                    if (DRV_SDSPI_TimerStart(dObj, DRV_SDSPI_WRITE_TIMEOUT_IN_MS) == false)
                    {
                        lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_TIMER);
                        break;
                    }
                    dObj->timerFlag = true;
                }

                if (dObj->timerExpired == true)
                {
                    dObj->timerFlag = false;
                    /* Abort the write operation as the card has failed to complete the operation
                       in time. */
                    lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_BUSY);
                }
                else
                {
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_WR_CHK_BSY;
                }
            }
            else
            {
                /* The card is out of the busy state. Stop the timer */
                (void) DRV_SDSPI_TimerStop(dObj);
                dObj->timerFlag = false;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_WRITE_COMPLETE_CHECK;
            }
            break;

        case DRV_SDSPI_TASK_WRITE_COMPLETE_CHECK:

            /* The media is done and is no longer busy. Go ahead and
               either send the next packet of data to the media, or the stop
               token if we are finished.
               */
            if (currentBufObj->command == (uint8_t)DRV_SDSPI_WRITE_MULTI_BLOCK)
            {
                currentBufObj->nBlocks --;
                dObj->cmd25BlocksDone++;
                if (currentBufObj->nBlocks == 0U)
                {
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_WRITE_STOP_TRAN_TOKEN;
                }
                else
                {
                    currentBufObj->buffer += DRV_SDSPI_MEDIA_BLOCK_SIZE;
                    currentBufObj->blockStart += (dObj->sdCardType == DRV_SDSPI_MODE_NORMAL) ?
                            DRV_SDSPI_MEDIA_BLOCK_SIZE : 1U;
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_WRITE_START_TOKEN;
                }
            }
            else
            {
                /* #1217: block accepted and programmed, card no longer busy. */
                dObj->writeInDoubt = DRV_SDSPI_WRITE_IN_DOUBT_NONE;

                if (currentBufObj->nBlocks > 1U)
                {
                    /* A multi-block request written as CMD24s (CRC on): next
                     * block. Addresses are bytes on a standard-capacity card
                     * (blockStart was shifted at BUFFER_IO_CHECK_DEVICE). */
                    currentBufObj->nBlocks--;
                    currentBufObj->buffer += DRV_SDSPI_MEDIA_BLOCK_SIZE;
                    currentBufObj->blockStart += (dObj->sdCardType == DRV_SDSPI_MODE_NORMAL) ?
                            DRV_SDSPI_MEDIA_BLOCK_SIZE : 1U;
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_PROCESS_WRITE;
                }
                else
                {
                    /* Send eight clock pulses */
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_SEND_DUMMY_CLOCK_PULSES;
                }
            }
            break;

        case DRV_SDSPI_TASK_WRITE_STOP_TRAN_TOKEN:

            dObj->pCmdResp[0] = DRV_SDSPI_DATA_STOP_TRAN_TOKEN;
            if (DRV_SDSPI_SPIWrite(dObj, dObj->pCmdResp, 1) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_WR_STP_TRN_DUMMY_PLS;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
                dObj->timerFlag = false;
            }
            else
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_ADD);
            }
            break;

        case DRV_SDSPI_TASK_WR_STP_TRN_DUMMY_PLS:

            if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_WR_STP_TRAN_CHK_BSY;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_ADD);
            }
            break;

        case DRV_SDSPI_TASK_WR_STP_TRAN_CHK_BSY:

            /* The media will now send busy token (0x00) bytes until it is
             * internally ready again (after the block is successfully
             * written and the card is ready to accept a new block). */
            if (DRV_SDSPI_SPIRead(dObj, dObj->pCmdResp, 1) == true)
            {
                dObj->nextTaskState = DRV_SDSPI_TASK_WR_STP_TRAN_BSY_STAT;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_SPI_STATUS;
            }
            else
            {
                lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_ADD);
            }
            break;

        case DRV_SDSPI_TASK_WR_STP_TRAN_BSY_STAT:

            if (dObj->pCmdResp[0] == 0x00U)
            {
                /* Kick start a timer with 250ms as the timeout value. If
                 * the card is still busy at the end of the timeout then
                 * abort the operation.  */
                if (dObj->timerFlag == false)
                {
                    if (DRV_SDSPI_TimerStart(dObj, DRV_SDSPI_WRITE_TIMEOUT_IN_MS) == false)
                    {
                        lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_TIMER);
                        break;
                    }
                    dObj->timerFlag = true;
                }

                if (dObj->timerExpired == true)
                {
                    dObj->timerFlag = false;
                    /* Abort the write operation as the card has failed to complete the operation
                       in time. */
                    lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_BUSY);
                }
                else
                {
                    dObj->taskBufferIOState = DRV_SDSPI_TASK_WR_STP_TRAN_CHK_BSY;
                }
            }
            else
            {
                /* The card is out of the busy state. Stop the timer */
                (void) DRV_SDSPI_TimerStop(dObj);
                dObj->timerFlag = false;
                /* #1217: the stop token was taken and programming finished. */
                dObj->writeInDoubt = DRV_SDSPI_WRITE_IN_DOUBT_NONE;
                dObj->taskBufferIOState = DRV_SDSPI_TASK_PROCESS_NEXT;
            }
            break;

        case DRV_SDSPI_TASK_READ_WRITE_ABORT:
            /* #1337: one of this request's transfers was running when it was
             * aborted. Hold here, the bus still taken, until it lands or the
             * drain times out (lDRV_SDSPI_AbortPassBegin), so it cannot land
             * after the request has reported and its caller refilled a buffer.
             * CS goes high now, as both branches below would do. */
            if (dObj->abortDraining && DRV_SDSPI_AbortedXferPending(dObj))
            {
                SYS_PORT_PinSet(dObj->chipSelectPin);
                break;
            }
            /* #1217: a CMD24 or CMD25 that may have reached the card. Its data
             * phase did not provably end, so the card may still be capturing
             * what the bus carries next. Re-send from the request in hand:
             * lDRV_SDSPI_CommandSend resyncs first (writeInDoubt), then the
             * same command goes out again with the intended data. CMD24s with
             * CRC on resume at the first block not confirmed: each CMD24's
             * busy ending confirms that block. A CMD25 is re-sent WHOLE: a
             * block's busy ending inside a CMD25 does not prove it was
             * programmed, since a card reports a programming failure on a
             * later block's token and only ACMD22 says how many were written
             * (SD Physical Layer Simplified Specification v6.00, 7.2.4), so
             * rewriting every block with the same data is the safe recovery
             * (codex audit of this follow-up). That holds for a CMD25 that
             * lost only its stop token too: reporting that as an error cost
             * real data on the bench (2026-11-10): the #1031 path split the
             * file, and in the unmount flush the file lost 64 KB that was on
             * the card.
             *
             * Only while this request still owns the card (sdState is
             * CARD_COMMAND from BUFFER_IO_CHECK_DEVICE). DRV_SDSPI_ReleaseBus
             * sets it IDLE, drops the outer lock and restarts detection, which
             * can free the request mid-retry (audit on PR #1237). Then the
             * write is reported failed, as before the retry existed, and the
             * next command's resync still keeps bus traffic out of the
             * sector. */
            if ((dObj->sdState == TASK_STATE_CARD_COMMAND) &&
                    (currentBufObj->opType == DRV_SDSPI_OPERATION_TYPE_WRITE) &&
                    ((currentBufObj->command == (uint8_t)DRV_SDSPI_WRITE_SINGLE_BLOCK) ||
                     (currentBufObj->command == (uint8_t)DRV_SDSPI_WRITE_MULTI_BLOCK)) &&
                    (dObj->writeInDoubt != DRV_SDSPI_WRITE_IN_DOUBT_NONE) &&
                    (dObj->writeInDoubtRetries < DRV_SDSPI_WRITE_IN_DOUBT_RETRIES) &&
                    !DRV_SDSPI_AbortedXferPending(dObj))   /* #1337: every submit would be refused */
            {
                dObj->writeInDoubtRetries++;
                /* A busy-wait abort may leave the write timer armed. */
                if (dObj->timerFlag == true)
                {
                    (void) DRV_SDSPI_TimerStop(dObj);
                    dObj->timerFlag = false;
                }
                /* See DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR. */
                SYS_PORT_PinSet(dObj->chipSelectPin);
                if (currentBufObj->command == (uint8_t)DRV_SDSPI_WRITE_MULTI_BLOCK)
                {
                    /* Back to the request's first block. buffer and blockStart
                     * advance for every completed block but the last (whose
                     * completion sends the stop token instead). */
                    const uint32_t done = dObj->cmd25BlocksDone;
                    const uint32_t advanced = (currentBufObj->nBlocks == 0U) ? (done - 1U) : done;
                    currentBufObj->nBlocks += done;
                    currentBufObj->buffer -= advanced * DRV_SDSPI_MEDIA_BLOCK_SIZE;
                    currentBufObj->blockStart -= advanced *
                            ((dObj->sdCardType == DRV_SDSPI_MODE_NORMAL) ? DRV_SDSPI_MEDIA_BLOCK_SIZE : 1U);
                    dObj->cmd25BlocksDone = 0U;
                }
                /* #1657: R1 is the refused command's reply for cause R1, else 0. */
                LOG_E("SD: write in doubt, re-sending blk=%lu n=%lu (try %u, cause=%.12s, R1=0x%02X)",
                        (unsigned long)currentBufObj->blockStart,
                        (unsigned long)currentBufObj->nBlocks,
                        (unsigned)dObj->writeInDoubtRetries,
                        lDRV_SDSPI_AbortName(dObj->ioAbortCause),
                        (unsigned)((dObj->ioAbortCause == DRV_SDSPI_ABORT_R1) ? dObj->ioAbortR1 : 0U));
                dObj->taskBufferIOState = DRV_SDSPI_TASK_PROCESS_WRITE;
                break;
            }
            /* Reset any of the error flags. */
        case DRV_SDSPI_TASK_PROCESS_NEXT:

            if (dObj->taskBufferIOState == DRV_SDSPI_TASK_PROCESS_NEXT)
            {
                currentBufObj->status = DRV_SDSPI_COMMAND_COMPLETED;
                evtStatus = DRV_SDSPI_EVENT_COMMAND_COMPLETE;
            }
            else
            {
                currentBufObj->status = DRV_SDSPI_COMMAND_ERROR_UNKNOWN;
                evtStatus = DRV_SDSPI_EVENT_COMMAND_ERROR;
                /* #1217: one line per failed write request, naming what
                 * abandoned its last attempt. What abandons writes in the
                 * field is still unknown; this is how a field log answers it. */
                if (currentBufObj->opType == DRV_SDSPI_OPERATION_TYPE_WRITE)
                {
                    LOG_E("SD: write failed blk=%lu n=%lu tries=%u cause=%.12s",
                            (unsigned long)currentBufObj->blockStart,
                            (unsigned long)currentBufObj->nBlocks,
                            (unsigned)dObj->writeInDoubtRetries + 1U,
                            lDRV_SDSPI_AbortName(dObj->ioAbortCause));
                }
                /* #1217: see DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR. */
                SYS_PORT_PinSet(dObj->chipSelectPin);
            }

            (void) DRV_SDSPI_SPIExclusiveAccess(dObj, false);

            /* Get the client object that owns this buffer */
            clientObj = &((DRV_SDSPI_CLIENT_OBJ *)dObj->clientObjPool)[currentBufObj->clientHandle & DRV_SDSPI_INDEX_MASK];
            if(clientObj->eventHandler != NULL)
            {
                /* Call the event handler */
                clientObj->eventHandler((SYS_MEDIA_BLOCK_EVENT)evtStatus,
                        (DRV_SDSPI_COMMAND_HANDLE)currentBufObj->commandHandle, clientObj->context);
            }

            /* Free the completed buffer */
            lDRV_SDSPI_RemoveBufferObjFromList(dObj);

            dObj->sdState = TASK_STATE_IDLE;
            dObj->taskBufferIOState = DRV_SDSPI_BUFFER_IO_CHECK_DEVICE;
            break;

        default:
                 /* Nothing to do */
            break;
    }

    if (OSAL_MUTEX_Unlock(&dObj->transferMutex) != OSAL_RESULT_SUCCESS)
    {
        SYS_ASSERT(false, "SDCard Driver: OSAL_MUTEX_Unlock failed");
    }
}
// *****************************************************************************
// *****************************************************************************
// Section: Driver Interface Function Definitions
// *****************************************************************************
// *****************************************************************************
SYS_MODULE_OBJ DRV_SDSPI_Initialize
(
    const SYS_MODULE_INDEX drvIndex,
    const SYS_MODULE_INIT  * const init
)
{
    const DRV_SDSPI_INIT* sdSPIInit = (const DRV_SDSPI_INIT *)init;
    DRV_SDSPI_OBJ* dObj = NULL;
    uint32_t i;

    /* Validate the request */
    if(drvIndex >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return SYS_MODULE_OBJ_INVALID;
    }

    dObj = &gDrvSDSPIObj[drvIndex];

    if(dObj->inUse == true)
    {
        return SYS_MODULE_OBJ_INVALID;
    }

    /* Initialize the driver object's structure members */
    (void) memset (dObj, 0, sizeof(DRV_SDSPI_OBJ));

    if (OSAL_MUTEX_Create(&dObj->transferMutex) == OSAL_RESULT_FAIL)
    {
        /* If the mutex was not created because the memory required to
        hold the mutex could not be allocated then NULL is returned. */
        return SYS_MODULE_OBJ_INVALID;
    }

    if (OSAL_MUTEX_Create(&dObj->clientMutex) == OSAL_RESULT_FAIL)
    {
        /* If the mutex was not created because the memory required to
        hold the mutex could not be allocated then NULL is returned. */
        return SYS_MODULE_OBJ_INVALID;
    }

    dObj->spiDrvIndex           = sdSPIInit->spiDrvIndex;
    dObj->spiDrvHandle          = DRV_HANDLE_INVALID;
    dObj->expectedXferHandle    = DRV_SPI_TRANSFER_HANDLE_INVALID;
    for (uint8_t slot = 0; slot < DRV_SDSPI_ABORTED_XFER_SLOTS; slot++)
    {
        dObj->abortedXferHandles[slot] = DRV_SPI_TRANSFER_HANDLE_INVALID;
    }
    dObj->abortedXferIdx        = 0U;

    dObj->status                = SYS_STATUS_UNINITIALIZED;
    dObj->inUse                 = true;
    dObj->nClients              = 0;
    dObj->numClients            = sdSPIInit->numClients;
    dObj->bufferObjPool         = sdSPIInit->bufferObjPool;
    dObj->bufferObjPoolSize     = sdSPIInit->bufferObjPoolSize;
    dObj->clientObjPool         = sdSPIInit->clientObjPool;
    dObj->bufferObjList         = 0U;

    dObj->writeProtectPin       = sdSPIInit->writeProtectPin;
    dObj->chipSelectPin         = sdSPIInit->chipSelectPin;
    dObj->sdcardSpeedHz         = sdSPIInit->sdcardSpeedHz;
    dObj->csLockDepth           = 0U;
    dObj->csHeld              = false;
    dObj->csTrailTimeouts       = 0U;
    dObj->csHoldSkips           = 0U;
    /* #1337: .bss is not zeroed on an MCLR / IPE reset (#409). */
    dObj->submitSeq             = 0U;
    dObj->refuseThroughSeq      = 0U;
    dObj->refuseArmed           = false;
    dObj->abortLandings         = 0U;
    /* #1657 */
    dObj->detPolls              = 0U;
    dObj->detFails              = 0U;
    dObj->detFailR1             = 0U;
    dObj->detFailNoReply        = 0U;
    dObj->detFailCmd            = 0U;
    dObj->detFailCid            = 0U;
    dObj->detFailReleased       = 0U;
    dObj->detPollsAfterOther    = 0U;
    dObj->detFailsAfterOther    = 0U;
    dObj->detPollsLastBit0      = 0U;
    dObj->detFailsLastBit0      = 0U;
    dObj->detPollsUncaptured    = 0U;
    dObj->detRingSeq            = 0U;
    dObj->wrR1Seq               = 0U;
    dObj->ioAbortR1             = 0U;
    dObj->cmdNoReply            = false;
    dObj->cmdR1Read             = false;
    dObj->cmdResyncFail         = false;
    dObj->detXferAccepted       = false;
    dObj->abortDrainStart       = 0U;
    dObj->abortDraining         = false;
    dObj->abortSuspect          = false;
    dObj->abortDrains           = 0U;
    dObj->abortDrainTimeouts    = 0U;
    dObj->abortDequeued         = 0U;
    dObj->abortRefused          = 0U;
    dObj->pollingIntervalMs     = sdSPIInit->pollingIntervalMs;
    dObj->detachedPollCount     = 0U;
    /* #756: forced-detect-poll request/ack pair and its rate limiter. Reset
     * explicitly here rather than left to a file-scope initializer, because
     * gDrvSDSPIObj lives in .bss and crt0 does NOT zero it on an MCLR / IPE
     * flash reset (#409). An unzeroed detectForceEver would make the first
     * force of a session depend on a garbage timestamp, and an unzeroed
     * req/ack pair would either fire a phantom poll at boot or swallow the
     * first real one. */
    dObj->detectForceReq        = 0U;
    dObj->detectForceAck        = 0U;
    dObj->detectForceAt         = 0U;
    dObj->detectForceEver       = false;
    /* #1217: fast mode by default, matching sd_card_manager_settings_t's
     * .crcProtect default (CommonRuntimeDefaults.h); SD:PROTect 1 opts in.
     * Protected mode is not the default because its per-sector bus lock
     * starves a WiFi control session during SD logging (#1234). */
    dObj->crcRequested          = false;
    dObj->reinitRequested       = false;
    dObj->detachRequested       = false;   /* #1422 */
    dObj->detachHoldMs          = 0U;
    dObj->detachHoldActive      = false;
    dObj->detachHoldStart       = 0U;
    dObj->sdspiTokenCount       = 1;

    /* Reset the SDSPI attach/detach variables */
    dObj->isAttached            = DRV_SDSPI_IS_DETACHED;
    dObj->isAttachedLastStatus  = DRV_SDSPI_IS_DETACHED;
    dObj->mediaState            = SYS_MEDIA_DETACHED;

    dObj->taskState             = DRV_SDSPI_TASK_OPEN_SPI;
    dObj->taskBufferIOState     = DRV_SDSPI_BUFFER_IO_CHECK_DEVICE;
    dObj->cmdDetectState        = DRV_SDSPI_CMD_DETECT_START_INIT;
    dObj->mediaInitState        = DRV_SDSPI_INIT_CHIP_DESELECT;
    dObj->spiTransferStatus     = DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE;

    /* Set up the pointers */
    dObj->pCmdResp              = &gDrvSDSPICmdResponseBuffer[drvIndex][0];
    dObj->pCsdData              = &gDrvSDSPICsdData[drvIndex][0];
    dObj->pCidData              = &gDrvSDSPICidData[drvIndex][0];
    dObj->pClkPulseData         = &gDrvSDSPIClkPulseData[drvIndex][0];

    for (i = 0; i < MEDIA_INIT_ARRAY_SIZE; i++)
    {
        dObj->pClkPulseData[i] = 0xFF;
    }

    /* De-assert Chip Select pin to begin with */
    SYS_PORT_PinSet(dObj->chipSelectPin);





    /* Register with file system*/
    if (sdSPIInit->isFsEnabled == true)
    {
        DRV_SDSPI_RegisterWithSysFs(drvIndex);
    }

    /* Update the status */
    dObj->status = SYS_STATUS_READY;

    /* Return the object structure */
    return ( (SYS_MODULE_OBJ)drvIndex );
}

SYS_STATUS DRV_SDSPI_Status (
    SYS_MODULE_OBJ object
)
{
    /* Validate the request */
    if( (object == (uint32_t)SYS_MODULE_OBJ_INVALID) || (object >= DRV_SDSPI_INSTANCES_NUMBER) )
    {
        return SYS_STATUS_UNINITIALIZED;
    }

    return (gDrvSDSPIObj[object].status);
}

/* #1337: the start of every DRV_SDSPI_Tasks pass. The watchdog can give up on
 * a transfer but cannot stop it: DRV_SPI has no cancel for a STARTED transfer,
 * so its DMA can still write its receive buffer (pCmdResp, diskio's
 * alignedBuffer, a client's buffer) at any time until it lands. While one is
 * pending nothing is submitted (DRV_SDSPI_SubmitRefused), no command frame is
 * built, no request starts and no detect poll runs; the request that aborted it
 * waits up to DRV_SDSPI_ABORT_DRAIN_MS for it (DRV_SDSPI_TASK_READ_WRITE_ABORT)
 * before reporting. Past that the drain has timed out: SD fails loudly, every
 * request refused at once, until it lands. One LOG_E per such episode. */
static void lDRV_SDSPI_AbortPassBegin(DRV_SDSPI_OBJ* dObj)
{
    const bool pending = DRV_SDSPI_AbortedXferPending(dObj);

    if (!pending)
    {
        dObj->abortDraining = false;
        dObj->abortSuspect = false;
        return;
    }
    if (dObj->abortDraining &&
            ((SYS_TIME_Counter64Get() - dObj->abortDrainStart) >=
             (uint64_t)SYS_TIME_MSToCount(DRV_SDSPI_ABORT_DRAIN_MS)))
    {
        dObj->abortDraining = false;
        dObj->abortDrainTimeouts++;
        if (!dObj->abortSuspect)
        {
            dObj->abortSuspect = true;
            LOG_E("SD: aborted transfer still running after %u ms; failing SD requests until it ends (#1337)",
                    (unsigned)DRV_SDSPI_ABORT_DRAIN_MS);
        }
    }
}

/* #1337: whether a request must be refused when it starts: an aborted transfer
 * is still pending, or one landed after this request's buffer may have been
 * filled (refuseThroughSeq, see lDRV_SDSPI_AbortLanded). */
static bool lDRV_SDSPI_RequestRefused(DRV_SDSPI_OBJ* dObj, const DRV_SDSPI_BUFFER_OBJ* bufObj)
{
    OSAL_CRITSECT_DATA_TYPE critState;
    bool armed;
    uint32_t through;

    if (DRV_SDSPI_AbortedXferPending(dObj))
    {
        return true;
    }
    critState = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
    armed = dObj->refuseArmed;
    through = dObj->refuseThroughSeq;
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, critState);
    if (!armed)
    {
        return false;
    }
    if ((int32_t)(bufObj->seq - through) <= 0)
    {
        return true;
    }
    /* Past the window, and nothing is pending, so no landing can re-arm it
     * until another abort is recorded by this task. */
    dObj->refuseArmed = false;
    return false;
}

void DRV_SDSPI_Tasks
(
    SYS_MODULE_OBJ object
)
{
    lDRV_SDSPI_AbortPassBegin(&gDrvSDSPIObj[object]);
    lDRV_SDSPI_AttachDetachTasks (object);
    lDRV_SDSPI_BufferIOTasks (object);
}

/* DAQiFi addition (#925): does THIS driver currently hold the shared bus's
 * exclusive lock?
 *
 * Read-only companion to DRV_SDSPI_ReleaseBus below. It exists because
 * ReleaseBus is not free to call speculatively: it resets cmdDetectState to
 * DRV_SDSPI_CMD_DETECT_START_INIT, whose first pass returns IS_DETACHED (the
 * local cardStatus is initialised DETACHED and that state never sets it), so
 * on a mounted card lDRV_SDSPI_Tasks sees ATTACHED -> DETACHED, publishes
 * SYS_MEDIA_DETACHED and drops the buffer objects -- an unmount. That is the
 * right price when the bus really is stuck; it is a gratuitous remount when it
 * is not. Callers gate on this first.
 *
 * Deliberately NOT expressed as "sdState == TASK_STATE_IDLE while the lock is
 * held", which looks like the leak signature and is not one: media
 * initialisation takes the lock in DRV_SDSPI_INIT_INCR_CLK_SPD_STAT and
 * releases it in DRV_SDSPI_INIT_PROCESS_CID, and sdState is IDLE across that
 * whole span (the attach transition set it in DRV_SDSPI_CMD_DETECT_RESET_SDCARD).
 * Separating a leak from a legitimate hold is therefore the CALLER's job, and
 * it is done with time, not with FSM state. Read
 * SD_BUS_LEAK_DWELL_MS in app_freertos.c for the rule the caller actually
 * applies -- and note in particular that "every legitimate hold is bounded by
 * the #567 transfer watchdog" is FALSE, so do not reason from it here either.
 * Three wait states in THIS file hold the lock while polling
 * spiTransferStatus with no timer armed and a bare "nothing to do" else:
 * DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT on the once-per-second
 * post-attach re-verify path, and DRV_SDSPI_INIT_PROCESS_CSD /
 * DRV_SDSPI_INIT_PROCESS_CID inside media init. A hold observed there for
 * minutes is not necessarily a #567 regression to escalate; it may be one of
 * those, which the #925 dwell recovers from by design. (This sentence is the
 * TWIN of the one #925's round-1 audit corrected in app_freertos.c; round 2
 * found it still standing here.) #1706 has since armed all three with the
 * #567 watchdog (lDRV_SDSPI_DataWaitStatus), so a lost completion there now
 * ends within DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS; the #925 dwell stays the
 * backstop for any hold nothing else ends. */
bool DRV_SDSPI_HoldsBus(SYS_MODULE_OBJ object)
{
    const DRV_SDSPI_OBJ* dObj;

    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return false;
    }

    dObj = (const DRV_SDSPI_OBJ*)&gDrvSDSPIObj[object];
    return DRV_SPI_IsExclusiveHolder(dObj->spiDrvHandle);
}

/* DAQiFi addition (#WINC-recovery, 2026-07-02): release the shared-bus
 * exclusive lock before the app stops driving DRV_SDSPI_Tasks.
 *
 * The attach-detect FSM holds the underlying DRV_SPI instance's exclusive
 * lock ACROSS task iterations (lock in CMD_DETECT_CHK_FOR_CARD /
 * CHK_FOR_DETCH, unlock several iterations later in the caller).  If the
 * app parks the SD task mid-cycle (WiFi FW-update / WiFi-streaming SPI
 * handoff, power-down), the lock is never released and every transfer from
 * the other client on the bus (WINC1500) is silently rejected by
 * DRV_SPI_WriteTransferAdd until reboot — observed as WiFi FW version
 * 0.0.0, bogus chip IDs, and NACKed WINC flash updates.
 *
 * Fully unwinds the recursive exclusive count and resets the detect/cmd
 * FSMs so polling restarts cleanly when the app resumes DRV_SDSPI_Tasks.
 */
void DRV_SDSPI_ReleaseBus(SYS_MODULE_OBJ object)
{
    DRV_SDSPI_OBJ* dObj;
    uint8_t unwind;

    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return;
    }

    dObj = (DRV_SDSPI_OBJ*)&gDrvSDSPIObj[object];

    /* Disarm the #567 bus-completion watchdog if it is running. */
    if (dObj->spiXferTimerFlag == true)
    {
        (void) DRV_SDSPI_SpiXferTimerStop(dObj);
        dObj->spiXferTimerFlag = false;
    }

    /* Same for the command timer: an R1b wait or a #1217 resync may be running,
     * and cmdState is reset below. writeInDoubt is deliberately NOT cleared:
     * releasing the bus says nothing about what the card is waiting for. */
    if (dObj->cmdRespTmrFlag == true)
    {
        (void) DRV_SDSPI_CmdResponseTimerStop(dObj);
        dObj->cmdRespTmrFlag = false;
    }

    /* Unwind the recursive exclusive-use count.  The unlock call returns
     * true while this client still holds the lock and false once the
     * handle no longer matches (fully released / never held).  Bounded to
     * defend against semantics changes in DRV_SPI_ExclusiveUse. */
    for (unwind = 0; unwind < 16U; unwind++)
    {
        if (DRV_SDSPI_SPIExclusiveAccess(dObj, false) == false)
        {
            break;
        }
    }

    if (unwind > 0U)
    {
        LOG_E("SD: released SPI exclusive lock on suspend (depth=%u)", (unsigned)unwind);
    }

    /* Force the SD chip-select inactive (Qodo #587). DRV_SPI asserts CS at
     * transfer start and deasserts it in its completion path — the exact path
     * that is missing in the lost-completion wedge this function recovers
     * from. Without this, the WINC could take the bus with the SD card still
     * selected (active-low CS). Harmless when already deasserted. */
    SYS_PORT_PinSet(dObj->chipSelectPin);

    /* Clear a stale in-flight transfer status so the resumed FSM (and the
     * CommandSend watchdog keyed on IN_PROGRESS) starts from a settled state
     * instead of burning a timeout on a transfer that no longer exists. Its
     * late completion, if any, must be ignored by the callback. */
    /* #1235 r5: a resync cut short here is an exit like any other, and it needs
     * no scan of its own. The abort is recorded (DRV_SDSPI_AbortedXferRecord,
     * which marks the transfer's receive buffer late when DRV_SPI still holds
     * it) and the buffer is left as it is: resyncRxUnscanned stays set for
     * whatever was delivered, completed or not (audit r4: a completion lost
     * after the DMA had delivered 0xE5), and lDRV_SDSPI_WriteResyncRxReset scans
     * it, whatever it holds by then, before the next resync transfer reuses it. */
    DRV_SDSPI_AbortedXferRecord(dObj);
    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;

    /* #1657: a detect poll in flight is abandoned here, and detection restarts
     * from START_INIT, which reports the card removed. That is a poll ending
     * in a removal like any other, so it is counted, as 'A': the release is
     * the cause. Its command's own outcome is not judged: a transfer may have
     * finished that the state machine has not consumed yet, and guessing what
     * it would have made of it is how a healthy poll gets a failure kind. */
    if ((dObj->cmdDetectState == DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND) ||
        (dObj->cmdDetectState == DRV_SDSPI_CMD_DETECT_CHK_FR_DETACH_RD_CID_DAT) ||
        (dObj->cmdDetectState == DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT))
    {
        lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'A');
    }

    /* Restart detection from scratch when polling resumes. */
    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_START_INIT;
    dObj->cmdState = DRV_SDSPI_CMD_FRAME_PACKET;
    dObj->sdState = TASK_STATE_IDLE;

    /* #1217 (audit on PR #1237): a request in flight does not survive the
     * release. It no longer owns the card or the lock, and detection restarts
     * underneath it, so continuing it would send its next command unowned,
     * and a frame left in pCmdResp can go out later under the detect FSM's own
     * command. On resume it completes with an error instead (no re-send:
     * sdState is IDLE), and a write in doubt is left to the resync, which
     * writeInDoubt still triggers. PROCESS_NEXT is a request that already
     * finished, so it keeps its success. */
    if ((dObj->taskBufferIOState != DRV_SDSPI_BUFFER_IO_CHECK_DEVICE) &&
            (dObj->taskBufferIOState != DRV_SDSPI_TASK_PROCESS_QUEUE) &&
            (dObj->taskBufferIOState != DRV_SDSPI_TASK_PROCESS_NEXT))
    {
        if (dObj->timerFlag == true)
        {
            (void) DRV_SDSPI_TimerStop(dObj);
            dObj->timerFlag = false;
        }
        /* #1217: in the shipped firmware no WRITE should reach this branch.
         * Every write is driven to completion synchronously: FatFs's
         * disk_write spins in diskio.c's disk_checkCommandStatus on the media
         * manager's TransferTask, which runs DRV_SDSPI_Tasks, and the media
         * manager's own read-modify-write waits the same way. Every
         * ReleaseBus caller runs on that same SD task, between those calls.
         * The one asynchronous request is the media manager's sector-0 read
         * at mount (SYS_FS_MEDIA_MANAGER_Tasks), a read, which is safe to end.
         * A write ended here loses its re-send, so a field log showing this
         * line for a write means that reasoning has stopped holding. */
        LOG_E("SD: bus released with a request in flight (state=%u)",
                (unsigned)dObj->taskBufferIOState);
        lDRV_SDSPI_IoAbort(dObj, DRV_SDSPI_ABORT_RELEASE);
    }
}

DRV_HANDLE DRV_SDSPI_Open
(
    const SYS_MODULE_INDEX drvIndex,
    const DRV_IO_INTENT ioIntent
)
{
    uint32_t iClient;
    DRV_SDSPI_CLIENT_OBJ* clientObj = NULL;
    DRV_SDSPI_OBJ* dObj = NULL;

    /* Validate the request */
    if (drvIndex >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return DRV_HANDLE_INVALID;
    }

    /* Allocate the driver object and set the operation flag to be in use */
    dObj = (DRV_SDSPI_OBJ*)&gDrvSDSPIObj[drvIndex];

    if(dObj->status != SYS_STATUS_READY)
    {
        return DRV_HANDLE_INVALID;
    }

    /* Acquire the instance specific mutex to protect the instance specific
     * client pool */
    if (OSAL_MUTEX_Lock(&dObj->clientMutex , OSAL_WAIT_FOREVER ) == OSAL_RESULT_FAIL)
    {
        return DRV_HANDLE_INVALID;
    }

    /* Flag error if max number of clients are already open.
     * Flag error if driver was already opened exclusively.
     * Flag error if the client is trying to open the driver exclusively
     * when it is already open by other clients in non-exclusive mode.
     * */
    if((dObj->inUse == false) ||
       (dObj->isExclusive == true) ||
       (dObj->nClients >= dObj->numClients) ||
       ((dObj->nClients > 0U) && (((uint32_t)ioIntent & (uint32_t)DRV_IO_INTENT_EXCLUSIVE) != 0U)))
    {
        (void) OSAL_MUTEX_Unlock( &dObj->clientMutex);
        return DRV_HANDLE_INVALID;
    }

    for(iClient = 0; iClient != dObj->numClients; iClient++)
    {
        if(((DRV_SDSPI_CLIENT_OBJ *)dObj->clientObjPool)[iClient].inUse == false)
        {
            /* This means we have a free client object to use */

            clientObj = &((DRV_SDSPI_CLIENT_OBJ *)dObj->clientObjPool)[iClient];
            clientObj->inUse        = true;
            clientObj->context      = 0;
            clientObj->intent       = ioIntent;
            clientObj->drvIndex     = drvIndex;

            if(((uint32_t)ioIntent & (uint32_t)DRV_IO_INTENT_EXCLUSIVE) != 0U)
            {
                /* Set the driver exclusive flag */
                dObj->isExclusive = true;
            }

            dObj->nClients++;

            /* Generate and save the client handle in the client object, which will
             * be then used to verify the validity of the client handle.
             */
            clientObj->clientHandle = (DRV_HANDLE)lDRV_SDSPI_MAKE_HANDLE(dObj->sdspiTokenCount,
                    (uint8_t)drvIndex, (uint8_t)iClient);

            /* Increment the instance specific token counter */
            dObj->sdspiTokenCount = lDRV_SDSPI_UPDATE_TOKEN(dObj->sdspiTokenCount);
            break;
        }
    }

     (void) OSAL_MUTEX_Unlock(&dObj->clientMutex);

    /* Driver index is the handle */
    return (clientObj != NULL) ? ((DRV_HANDLE)clientObj->clientHandle) : DRV_HANDLE_INVALID;
}

void DRV_SDSPI_Close (
    DRV_HANDLE handle
)
{
    DRV_SDSPI_OBJ* dObj = NULL;
    DRV_SDSPI_CLIENT_OBJ* clientObj = NULL;

    clientObj = lDRV_SDSPI_DriverHandleValidate(handle);
    if (clientObj == NULL)
    {
        return;
    }

    dObj = (DRV_SDSPI_OBJ* )&gDrvSDSPIObj[clientObj->drvIndex];

    /* Guard against multiple threads trying to open/close the driver */
    if (OSAL_MUTEX_Lock(&dObj->clientMutex , OSAL_WAIT_FOREVER ) == OSAL_RESULT_FAIL)
    {
        return;
    }

    lDRV_SDSPI_RemoveClientBuffersFromList (dObj, clientObj);

    /* Reduce the number of clients */
    dObj->nClients --;

    /* Reset the exclusive flag */
    dObj->isExclusive = false;

    /* Free the client object */
    clientObj->inUse = false;

    (void) OSAL_MUTEX_Unlock(&dObj->clientMutex);
}

static void DRV_SDSPI_SetupXfer(
    const DRV_HANDLE handle,
    DRV_SDSPI_COMMAND_HANDLE* commandHandle,
    void* buffer,
    uint32_t blockStart,
    uint32_t nBlocks,
    DRV_SDSPI_OPERATION_TYPE opType
)
{
    DRV_SDSPI_CLIENT_OBJ* clientObj = NULL;
    DRV_SDSPI_BUFFER_OBJ* bufferObj = NULL;
    DRV_SDSPI_OBJ* dObj = NULL;

    if (commandHandle != NULL)
    {
        *commandHandle = DRV_SDSPI_COMMAND_HANDLE_INVALID;
    }
    if ((buffer == NULL) || (nBlocks == 0U))
    {
        return;
    }

    clientObj = lDRV_SDSPI_DriverHandleValidate(handle);

    if (clientObj == NULL)
    {
        return;
    }

    dObj = (DRV_SDSPI_OBJ* )&gDrvSDSPIObj[clientObj->drvIndex];

    if (dObj->mediaState != SYS_MEDIA_ATTACHED)
    {
        return;
    }

    if (opType == DRV_SDSPI_OPERATION_TYPE_READ)
    {
        if (((uint32_t)clientObj->intent & (uint32_t)DRV_IO_INTENT_READ) == 0U)
        {
            return;
        }
        if ((((uint64_t)blockStart + nBlocks) > dObj->mediaGeometryTable[SYS_MEDIA_GEOMETRY_TABLE_READ_ENTRY].numBlocks))
        {
            return;
        }
    }
    else
    {
        if (((uint32_t)clientObj->intent & (uint32_t)DRV_IO_INTENT_WRITE) == 0U)
        {
            return;
        }
        if ((((uint64_t)blockStart + nBlocks) > dObj->mediaGeometryTable[SYS_MEDIA_GEOMETRY_TABLE_WRITE_ENTRY].numBlocks))
        {
            return;
        }
        /* Return error if the card is write protected */
        if (dObj->isWriteProtected != 0U)
        {
            return;
        }
    }

    if (OSAL_MUTEX_Lock(&dObj->transferMutex, OSAL_WAIT_FOREVER) != OSAL_RESULT_SUCCESS)
    {
        return;
    }

    bufferObj = lDRV_SDSPI_FreeBufferObjectGet(clientObj);

    if (bufferObj != NULL)
    {
        /* #1337: the request's place in submission order. The caller filled
         * the buffer BEFORE this call, and this is the only task that submits
         * (every caller is the SD task), so the number is taken after the
         * fill; lDRV_SDSPI_AbortLanded's +1 covers a landing between the two.
         * The ISR reads submitSeq as one aligned 32-bit word, and it is
         * volatile, so it sees either the old number or the new one; either
         * way this request is refused (seq <= refuseThroughSeq). The two hooks
         * are empty on target; the host model lands a transfer there. */
        DRV_SDSPI_TEST_HOOK_SEQ(0);
        bufferObj->seq           = dObj->submitSeq + 1U;
        dObj->submitSeq          = bufferObj->seq;
        DRV_SDSPI_TEST_HOOK_SEQ(1);
        bufferObj->clientHandle  = handle;
        bufferObj->buffer        = buffer;
        bufferObj->blockStart    = blockStart;
        bufferObj->nBlocks       = nBlocks;
        bufferObj->opType        = opType;
        bufferObj->status        = DRV_SDSPI_COMMAND_QUEUED;

        if (commandHandle != NULL)
        {
            *commandHandle = bufferObj->commandHandle;
        }
        /* Add the buffer object to the linked list */
        (void) lDRV_SDSPI_BufferObjectAddToList (dObj, bufferObj);
    }

    (void) OSAL_MUTEX_Unlock(&dObj->transferMutex);
}

void DRV_SDSPI_AsyncRead
(
    const DRV_HANDLE handle,
    DRV_SDSPI_COMMAND_HANDLE* commandHandle,
    void* targetBuffer,
    uint32_t blockStart,
    uint32_t nBlocks
)
{
    DRV_SDSPI_SetupXfer(
        handle,
        commandHandle,
        targetBuffer,
        blockStart,
        nBlocks,
        DRV_SDSPI_OPERATION_TYPE_READ
    );
}

void DRV_SDSPI_AsyncWrite
(
    const DRV_HANDLE handle,
    DRV_SDSPI_COMMAND_HANDLE* commandHandle,
    void* sourceBuffer,
    uint32_t blockStart,
    uint32_t nBlocks
)
{
    DRV_SDSPI_SetupXfer(
        handle,
        commandHandle,
        sourceBuffer,
        blockStart,
        nBlocks,
        DRV_SDSPI_OPERATION_TYPE_WRITE
    );
}

DRV_SDSPI_COMMAND_STATUS DRV_SDSPI_CommandStatusGet (
    const DRV_HANDLE handle,
    const DRV_SDSPI_COMMAND_HANDLE commandHandle
)
{
    DRV_SDSPI_CLIENT_OBJ* clientObj;
    DRV_SDSPI_BUFFER_OBJ* bufferPool;
    DRV_SDSPI_OBJ* dObj;
    uint32_t bufferIndex;

    clientObj = lDRV_SDSPI_DriverHandleValidate (handle);

    if ((clientObj == NULL) || (commandHandle == DRV_SDSPI_COMMAND_HANDLE_INVALID))
    {
        return DRV_SDSPI_COMMAND_ERROR_UNKNOWN;
    }

    dObj = (DRV_SDSPI_OBJ* )&gDrvSDSPIObj[clientObj->drvIndex];

    bufferPool = (DRV_SDSPI_BUFFER_OBJ*)dObj->bufferObjPool;
    bufferIndex = commandHandle & DRV_SDSPI_INDEX_MASK;

    if (bufferIndex >= dObj->bufferObjPoolSize)
    {
        return DRV_SDSPI_COMMAND_ERROR_UNKNOWN;
    }

    /* Check if the buffer object is still valid */
    if (bufferPool[bufferIndex].commandHandle == commandHandle)
    {
        /* Return the last known buffer object status */
        return bufferPool[bufferIndex].status;
    }
    else
    {
        /* This means that object has been re-used by another request. Indicate
         * that the operation is completed.  */
        return (DRV_SDSPI_COMMAND_COMPLETED);
    }
}

SYS_MEDIA_GEOMETRY* DRV_SDSPI_GeometryGet (
    const DRV_HANDLE handle
)
{
    DRV_SDSPI_CLIENT_OBJ* clientObj = NULL;
    DRV_SDSPI_OBJ* dObj = NULL;
    SYS_MEDIA_GEOMETRY* mediaGeometryObj = NULL;

    clientObj = lDRV_SDSPI_DriverHandleValidate (handle);

    if (clientObj != NULL)
    {
        dObj = (DRV_SDSPI_OBJ* )&gDrvSDSPIObj[clientObj->drvIndex];
        mediaGeometryObj = &dObj->mediaGeometryObj;
    }

    return mediaGeometryObj;
}

void DRV_SDSPI_EventHandlerSet (
    const DRV_HANDLE handle,
    const void* eventHandler,
    const uintptr_t context
)
{
    DRV_SDSPI_CLIENT_OBJ* clientObj = NULL;

    clientObj = lDRV_SDSPI_DriverHandleValidate (handle);

    if (clientObj != NULL)
    {
        /* Set the event handler */
        clientObj->eventHandler = (DRV_SDSPI_EVENT_HANDLER)eventHandler;
        clientObj->context = context;
    }
}
/* #756: the SD rail has just been restored (STANDBY -> powered).

   While the device is in STANDBY the SD task does not run DRV_SDSPI_Tasks,
   so the attach FSM still holds whatever it concluded before power went:
   usually ATTACHED, about a card that has since been unpowered and is now an
   uninitialised card in SD mode. Left alone, it finds that out the slow way.
   Its first poll after resume only records the detach (ReleaseBus reset
   cmdDetectState to START_INIT, whose set-up pass reports DETACHED), and the
   re-attach waits for the next poll, one cadence interval later. Measured on
   the bench (lane nq-d, 2026-11-11): one SD:SPACe? sent 0.7 s after
   SYST:POW:STAT? read 1 answered "No SD Card Detected" 4/4; with this, 4/4
   succeed at 0.3 s.

   So this sends the FSM straight to CHECK_DEVICE, where its own stock detach
   branch runs at once, and publishes a forced poll expiry so the poll after
   that one -- the one that resets and initialises the card -- does not wait
   out the cadence either.

   It runs HERE, synchronously, on the SD task before that task resumes
   pumping the driver -- not as a flag the FSM consumes later. A deferred
   request can be served after the card has already re-initialised and a read
   has taken the SPI lock, and tearing the card down then would strand that
   lock (#756 audit r1). At this point nothing can be in flight: every way into
   the SD task's wait-for-power state goes through
   app_SDCard_GracefulShutdown, whose every exit calls DRV_SDSPI_ReleaseBus,
   which ends any request and unwinds the lock; and the driver has not run
   since.

   The detach itself is NOT done here. CHECK_DEVICE's own detach branch does
   it (buffer objects, mediaState, the SPI lock), exactly as on the stock
   path; this only removes the two waits in front of it. Before the first
   resume (taskState still OPEN_SPI, i.e. boot) there is nothing to undo, so
   this does nothing. Called from the SD task only. */
void DRV_SDSPI_MediaPowerCycled(SYS_MODULE_OBJ object)
{
    DRV_SDSPI_OBJ* dObj;
    OSAL_CRITSECT_DATA_TYPE critState;

    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return;
    }
    dObj = &gDrvSDSPIObj[object];

    if (OSAL_MUTEX_Lock(&dObj->transferMutex, OSAL_WAIT_FOREVER) != OSAL_RESULT_SUCCESS)
    {
        return;
    }
    if (dObj->taskState != DRV_SDSPI_TASK_OPEN_SPI)
    {
        /* Cancel the cadence timer for the same SYS_TIME slot reason as the
           forced-expiry path in TASK_WAIT_POLLING_TIMER_EXPIRE. A media-init
           timer may also be armed if power went mid-init; that init is void
           now (the card lost power), so stop it and restart init from its
           first step for the next attach. */
        (void) SYS_TIME_TimerDestroy(dObj->cardPollingTmrHandle);
        dObj->cardPollingTmrHandle = SYS_TIME_HANDLE_INVALID;
        dObj->cardPollingTimerExpired = false;
        if (dObj->timerFlag == true)
        {
            (void) DRV_SDSPI_TimerStop(dObj);
            dObj->timerFlag = false;
        }
        dObj->mediaInitState = DRV_SDSPI_INIT_CHIP_DESELECT;
        dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_START_INIT;
        dObj->detachedPollCount = 0U;
        dObj->taskState = DRV_SDSPI_TASK_CHECK_DEVICE;

        /* Publish one forced expiry, outside DetectPollExpireNow's rate
           limiter: this is once per power-up, not per command, and the
           limiter's 1 s floor is precisely the wait being removed. Same
           critical section as the publisher's, for the same lost-increment
           reason. */
        critState = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
        dObj->detectForceReq++;
        OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, critState);
    }
    (void) OSAL_MUTEX_Unlock(&dObj->transferMutex);
}

/* #1217: SD:PROTect, called from the SCPI task while SD is disabled. */
void DRV_SDSPI_SetCrcMode(SYS_MODULE_OBJ object, bool protect)
{
    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return;
    }
    /* Two aligned single-word stores, each atomic on PIC32MZ. The driver task
     * reads crcRequested only at media init, which reinitRequested starts. */
    gDrvSDSPIObj[object].crcRequested = protect;
    gDrvSDSPIObj[object].reinitRequested = true;
}

/* #1422: SYST:STOR:SD:FAILNext 3, called from the SD task. Two aligned
   single-word stores, each atomic on PIC32MZ; holdMs is stored first, so the
   driver task cannot consume the request with a stale hold. */
void DRV_SDSPI_RequestDetach(SYS_MODULE_OBJ object, uint32_t holdMs)
{
    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return;
    }
    gDrvSDSPIObj[object].detachHoldMs = holdMs;
    gDrvSDSPIObj[object].detachRequested = true;
}

/* #1518: withdraw a RequestDetach the driver has not acted on. Call from the
   SD task: it also runs the driver and makes the request, so this never lands
   in the middle of the drop. A drop already taken, and its hold, stand. */
bool DRV_SDSPI_CancelDetach(SYS_MODULE_OBJ object)
{
    bool wasPending;

    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return false;
    }
    wasPending = gDrvSDSPIObj[object].detachRequested;
    gDrvSDSPIObj[object].detachRequested = false;
    return wasPending;
}

/* #1217: a SetCrcMode request an attached card has not yet been re-initialized
   for. A detached card needs nothing: its next init applies the new mode. Both
   reads are single aligned words. */
bool DRV_SDSPI_CrcModePending(SYS_MODULE_OBJ object)
{
    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return false;
    }
    return (gDrvSDSPIObj[object].reinitRequested == true) &&
            (gDrvSDSPIObj[object].isAttachedLastStatus == DRV_SDSPI_IS_ATTACHED);
}

/* #1217: CRC state and resync count for SYST:STOR:SD:INFO?. Both are single
   aligned words written only by the SD task, so a plain read is consistent. */
void DRV_SDSPI_GetCrcStats(SYS_MODULE_OBJ object, bool* crcEnabled, uint32_t* resyncs)
{
    bool on = false;
    uint32_t count = 0U;
    if (object < DRV_SDSPI_INSTANCES_NUMBER)
    {
        on = gDrvSDSPIObj[object].crcEnabled;
        count = gDrvSDSPIObj[object].resyncCount;
    }
    if (crcEnabled != NULL)
    {
        *crcEnabled = on;
    }
    if (resyncs != NULL)
    {
        *resyncs = count;
    }
}

/* #1235: resyncs whose filler block a CRC-checking card programmed. A single
   aligned byte written only by the SD task, so a plain read is consistent. */
uint32_t DRV_SDSPI_GetResyncFillerCount(SYS_MODULE_OBJ object)
{
    return (object < DRV_SDSPI_INSTANCES_NUMBER) ? gDrvSDSPIObj[object].resyncFillerCount : 0U;
}

/* #1657: see drv_sdspi.h. Copied in one critical section, the one the SD
   task counts a poll in, so a snapshot is never half a poll. */
void DRV_SDSPI_GetDetectStats(SYS_MODULE_OBJ object, DRV_SDSPI_DETECT_STATS* stats)
{
    const DRV_SDSPI_OBJ* dObj;
    OSAL_CRITSECT_DATA_TYPE crit;
    uint32_t n, first, i, k;

    if (stats == NULL)
    {
        return;
    }
    (void) memset(stats, 0, sizeof(*stats));
    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return;
    }
    dObj = &gDrvSDSPIObj[object];
    crit = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
    stats->polls = dObj->detPolls;
    stats->fails = dObj->detFails;
    stats->failR1 = dObj->detFailR1;
    stats->failNoReply = dObj->detFailNoReply;
    stats->failCmd = dObj->detFailCmd;
    stats->failCid = dObj->detFailCid;
    stats->failReleased = dObj->detFailReleased;
    stats->pollsAfterOther = dObj->detPollsAfterOther;
    stats->failsAfterOther = dObj->detFailsAfterOther;
    stats->pollsLastBit0 = dObj->detPollsLastBit0;
    stats->failsLastBit0 = dObj->detFailsLastBit0;
    stats->pollsUncaptured = dObj->detPollsUncaptured;
    stats->csTrailTimeouts = dObj->csTrailTimeouts;
    n = (dObj->detRingSeq < DRV_SDSPI_DETECT_RING_LEN) ? dObj->detRingSeq : DRV_SDSPI_DETECT_RING_LEN;
    first = dObj->detRingSeq - n;           /* sequence number of the oldest kept */
    for (i = 0U; i < n; i++)
    {
        k = (first + i) % DRV_SDSPI_DETECT_RING_LEN;
        stats->ringKind[i] = dObj->detRingKind[k];
        stats->ringR1[i] = dObj->detRingR1[k];
    }
    stats->ringCount = n;
    n = (dObj->wrR1Seq < DRV_SDSPI_DETECT_RING_LEN) ? dObj->wrR1Seq : DRV_SDSPI_DETECT_RING_LEN;
    first = dObj->wrR1Seq - n;
    for (i = 0U; i < n; i++)
    {
        stats->wrR1[i] = dObj->wrR1Ring[(first + i) % DRV_SDSPI_DETECT_RING_LEN];
    }
    stats->wrR1Count = n;
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, crit);
}

/* #1337: since-boot counters of aborted transfers. Aligned words, each written
   by one context, so plain reads are consistent per field. */
void DRV_SDSPI_GetAbortStats(SYS_MODULE_OBJ object, DRV_SDSPI_ABORT_STATS* stats)
{
    const DRV_SDSPI_OBJ* dObj;

    if (stats == NULL)
    {
        return;
    }
    (void) memset(stats, 0, sizeof(*stats));
    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return;
    }
    dObj = &gDrvSDSPIObj[object];
    stats->drains = dObj->abortDrains;
    stats->drainTimeouts = dObj->abortDrainTimeouts;
    stats->dequeued = dObj->abortDequeued;
    stats->refused = dObj->abortRefused;
    stats->lateLandings = dObj->abortLandings;
}

/* #1337: whether an aborted SD transfer is still held by DRV_SPI, so its
   receive buffer can still be written. Read-only (no prune), for other tasks:
   sd_card_manager_BufferOpInFlight keeps the streaming pool from being
   re-partitioned under it. */
bool DRV_SDSPI_AbortedXferIsPending(SYS_MODULE_OBJ object)
{
    const DRV_SDSPI_OBJ* dObj;

    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return false;
    }
    dObj = &gDrvSDSPIObj[object];
    for (uint8_t slot = 0; slot < DRV_SDSPI_ABORTED_XFER_SLOTS; slot++)
    {
        const DRV_SPI_TRANSFER_HANDLE h = dObj->abortedXferHandles[slot];
        if ((h != DRV_SPI_TRANSFER_HANDLE_INVALID) &&
                DRV_SPI_TransferIsPending(dObj->spiDrvHandle, h))
        {
            return true;
        }
    }
    return false;
}

/* #589: module-level card-presence query (DRV_SDSPI_IsAttached needs an open
   CLIENT handle; diagnostics like the WiFi jam advisory have none). */
bool DRV_SDSPI_IsCardAttached(SYS_MODULE_OBJ object)
{
    if (object >= DRV_SDSPI_INSTANCES_NUMBER)
    {
        return false;
    }
    return (gDrvSDSPIObj[object].isAttached == DRV_SDSPI_IS_ATTACHED);
}

/* #589 P1: reset the detect-poll backoff so an expected insertion (user just
   enabled SD / requested an operation) is noticed at the fast cadence.
   UNCHANGED by #756: this is the function `sd_card_manager.c`'s
   `sd_UpdateSettingsImpl` already calls unconditionally, including on the
   teardown path (`app_SDCard_GracefulShutdown`) right before the bus is
   handed to WiFi -- forcing the detect FSM into TASK_CHECK_DEVICE there
   would make it re-grab the SPI4 exclusive lock for "a gratuitous card
   remount for no benefit" (see the ratchet comment in app_freertos.c). A
   caller that needs the FSM to actually move NOW, not just reset the
   backoff counter for its next natural cycle, wants
   DRV_SDSPI_DetectPollExpireNow below instead -- kept as a SEPARATE
   function precisely so this one's existing callers and semantics don't
   change. */
void DRV_SDSPI_DetectPollKick(SYS_MODULE_OBJ object)
{
    if (object < DRV_SDSPI_INSTANCES_NUMBER)
    {
        LOG_D("SDSPI detect-poll kick (count was %u)",
              (unsigned)gDrvSDSPIObj[object].detachedPollCount);
        gDrvSDSPIObj[object].detachedPollCount = 0U;
    }
}

/* #756: DetectPollKick's urgent sibling, for a caller that must know NOW
 * (SCPI_CheckSDCardPresent's re-probe) rather than merely arming the FSM's
 * own next natural cycle. Zeroing detachedPollCount (what the plain kick
 * above does) only changes the interval TASK_START_POLLING_TIMER computes
 * the NEXT time it runs -- it does nothing to a timer ALREADY in flight,
 * which after the backoff engaged can be DRV_SDSPI_DETECT_BACKOFF_INTERVAL_MS
 * (5 s) out. This publishes a forced-expiry REQUEST that the FSM's
 * TASK_WAIT_POLLING_TIMER_EXPIRE state serves on the very next
 * DRV_SDSPI_Tasks() pass (the SD task runs it at a 1 ms cadence -- see
 * SD_CARD_MANAGER_TASK_DELAY_MS), cancelling the in-flight cadence timer as
 * it goes. A request raised while the FSM is in any other state stays
 * pending -- not lost -- until the FSM next reaches that state.
 *
 * WHAT THIS FUNCTION NO LONGER DOES, AND WHY (round-2 review, finding 5).
 *
 * It does not touch cardPollingTmrHandle or cardPollingTimerExpired. It used
 * to do both -- destroy the in-flight timer, then force the flag -- and that
 * three-step sequence raced the detect FSM's own three-step arm
 * (DRV_SDSPI_CardDetectPollingTimerStart in drv_sdspi_driver_interface.c:
 * clear the flag, register a new timer, publish its handle). Neither side
 * took a lock and nothing ordered them:
 *
 *   V  This runs on whichever task dispatched the SCPI command: the USB task
 *      at priority 7 (app_USBDeviceTask is created at 2 and self-boosts,
 *      app_freertos.c:316) or the WiFi task at priority 2 (app_WifiTask,
 *      never boosted). The arm runs wherever DRV_SDSPI_Tasks() is pumped,
 *      which today is only app_SDCardTask at priority 5.
 *   V  Scheduling is preemptive with time slicing (FreeRTOSConfig.h
 *      configUSE_PREEMPTION / configUSE_TIME_SLICING), so the SD task
 *      preempts a WiFi-context caller at any instruction AND a USB-context
 *      caller preempts the SD task at any instruction. The race is reachable
 *      from BOTH transports, in opposite directions -- not, as first
 *      supposed, only over TCP.
 *   V  It is reachable even without preemption: SYS_TIME_TimerDestroy and
 *      SYS_TIME_CallbackRegisterMS both enter SYS_TIME_ResourceLock, which
 *      takes a FreeRTOS mutex with OSAL_WAIT_FOREVER, so either side can
 *      BLOCK mid-sequence while the other runs.
 *
 * Three distinct losses followed. The comment that used to sit here argued
 * against none of them: it argued only that a `bool` store cannot TEAR,
 * which was true and beside the point. Lost updates across interleaved
 * multi-step sequences are a different failure than a torn access.
 *
 *   1. LOST FORCE. The arm's first step is an unconditional
 *      `cardPollingTimerExpired = false`. With the FSM spinning in
 *      TASK_CHECK_DEVICE (sdState != TASK_STATE_IDLE) when the force landed,
 *      it reaches TASK_START_POLLING_TIMER without ever having looked at the
 *      flag, and that store discards the force; the FSM then waits out a
 *      whole fresh interval. SD_PRESENCE_RECHECK_BOUND_MS is 500 ms and the
 *      FASTEST interval is 1000 ms, so the caller's bounded re-check is
 *      guaranteed to expire and a card that IS present is refused -- exactly
 *      the #756 symptom this change exists to remove.
 *   2. ORPHANED TIMER / LOST SLOT. The handle was read here and written
 *      there. A caller that loaded the handle before the SD task published a
 *      replacement destroyed the OLD value (already self-destroyed at its own
 *      expiry, so a no-op) and left the NEW timer armed with nothing tracking
 *      it. That timer then held one of the five SYS_TIME slots -- the single
 *      spare media init needs -- across TASK_CHECK_DEVICE and
 *      TASK_MEDIA_INIT, and later fired one unintended poll.
 *   3. STALLED FSM. Mirror image: a caller that destroyed the LIVE handle and
 *      was descheduled before forcing the flag left the FSM in
 *      TASK_WAIT_POLLING_TIMER_EXPIRE with no armed timer and nothing
 *      pending, so card insertion and removal both went unnoticed.
 *      Self-healing once the caller resumes, but for a priority-2 WiFi caller
 *      under streaming load that window is not bounded by anything.
 *
 * THE FIX. The force is published as an EDGE on a dedicated counter pair
 * (detectForceReq / detectForceAck, see drv_sdspi_local.h) that no other code
 * path resets, and BOTH timer operations -- cancel and arm -- now happen
 * inside lDRV_SDSPI_AttachDetachTasks' switch, in
 * TASK_WAIT_POLLING_TIMER_EXPIRE and TASK_START_POLLING_TIMER respectively.
 * That switch runs holding dObj->transferMutex for its whole body, so the two
 * are mutually excluded by a lock the arm path ALREADY takes -- no new lock,
 * and no reliance on which task happens to pump DRV_SDSPI_Tasks(). Every
 * access to cardPollingTmrHandle is now inside that mutex, so (2) and (3)
 * cannot be constructed at all, and (1) cannot happen because nothing but the
 * FSM's own acknowledgement retires a request. The slot-occupancy argument
 * the old TimerDestroy existed for is preserved and strengthened: the cancel
 * now happens at the exact moment the FSM decides to leave the wait for
 * TASK_CHECK_DEVICE, so no poll timer can still be armed when
 * TASK_MEDIA_INIT needs the spare slot. Latency is unchanged -- a pending
 * request is served on the next 1 ms SD pass, as the destroy-and-force pair
 * was.
 *
 * A critical section, not a mutex, is the right primitive for the publish:
 * the payload is one 32-bit increment plus the rate-limiter compare, i.e.
 * O(1) with no loop, no allocation and nothing that can block (mcu-hygiene
 * section 7). The reverse shape -- wrapping the SYS_TIME calls themselves --
 * is NOT available: both block on a FreeRTOS mutex (see above), which inside
 * taskENTER_CRITICAL is a deadlock rather than a heavy critical section.
 *
 * RATE LIMIT (round-2 review, finding 4). SCPI_CheckSDCardPresent calls this
 * on EVERY negative presence read, and a TCP caller never enters its blocking
 * re-check loop, so back-to-back absent-card commands would otherwise drive
 * card detection at command throughput -- each forced poll costing the shared
 * SPI4 bus a CMD exchange that interrupts the WiFi module, which is the exact
 * cost #589 P1's backoff was added to remove.
 *
 * The floor is dObj->pollingIntervalMs: the instance's own FAST detect
 * cadence (DRV_SDSPI_POLLING_INTERVAL_MS_IDX0, 1000 ms -- the value
 * TASK_START_POLLING_TIMER uses as pollMs whenever the backoff is not
 * engaged). That is the principled line rather than a number picked in
 * isolation. At or above it, forcing can never drive detection faster than
 * this driver polls unprompted whenever a card IS attached, a rate the system
 * already sustains continuously; below it, forcing asks the shared bus for
 * something the driver never does on its own. The backoff interval
 * (DRV_SDSPI_DETECT_BACKOFF_INTERVAL_MS, 5000 ms) would be wrong in the other
 * direction -- it would refuse a force that only asks for a poll the FSM was
 * about to perform anyway.
 *
 * Only the FORCE is gated. DRV_SDSPI_DetectPollKick still runs on every call,
 * so a caller whose force is rate-limited away still pins the FSM to the fast
 * 1 s cadence instead of the 5 s backoff. Its answer can therefore be up to
 * one fast interval stale where a forced poll would have been fresh; that is
 * accepted deliberately, because it applies only to a SECOND absent-card
 * command inside the same second, whose predecessor already forced a poll and
 * was told the card was absent.
 *
 * The rate-limiter state shares the publish's critical section rather than
 * being left best-effort. The section is mandatory for detectForceReq (a lost
 * increment is a lost request, i.e. failure (1) again), so covering the
 * timestamp compare-and-commit costs nothing extra. detectForceAt is 64-bit,
 * which is never an atomic access on PIC32MZ (mcu-hygiene section 3), so it
 * would have needed the section regardless.
 *
 * ⚠ #756 r6 CORRECTS THIS PARAGRAPH. It used to claim the section "makes the
 * limiter exact instead of letting two concurrent callers both pass it". It
 * does not, and two concurrent callers COULD both pass it: `nowCount` is
 * sampled outside the section, so a caller preempted between its sample and
 * the lock sees a detectForceAt newer than its own timestamp, underflows the
 * unsigned subtraction, and passes a gate that should have refused it. The
 * section makes the PUBLISH indivisible; it never made the LIMITER exact,
 * because one of the limiter's two operands is read before it is taken. The
 * gate below now rejects a stale sample explicitly, which is what makes the
 * limiter exact -- the section alone never could.
 *
 * HAND-EDITED. This file sits under config/default/, i.e. MCC/Harmony
 * territory: a regeneration would remove this function entirely with NO
 * build error (nothing stock calls it). Team direction (2026-06-10, see
 * FreeRTOSConfig.h) is that MCC/Harmony regeneration will not be used on
 * this codebase again, so this is a documentation hazard rather than a
 * live one -- but if a regen ever does happen, this whole function must be
 * restored (#756). */
void DRV_SDSPI_DetectPollExpireNow(SYS_MODULE_OBJ object)
{
    if (object < DRV_SDSPI_INSTANCES_NUMBER)
    {
        DRV_SDSPI_OBJ* const dObj = &gDrvSDSPIObj[object];
        OSAL_CRITSECT_DATA_TYPE critState;

        /* Unconditional, never rate-limited: the cheap half. Resetting
         * detachedPollCount only changes the interval the FSM's own next
         * TASK_START_POLLING_TIMER pass computes, so it costs the shared bus
         * nothing now and keeps the cadence fast for a caller whose force is
         * gated below. */
        DRV_SDSPI_DetectPollKick(object);

        /* Both operands are computed OUTSIDE the critical section.
         * SYS_TIME_Counter64Get masks the hardware timer interrupt and walks
         * the counter, and SYS_TIME_MSToCount is a 64-bit multiply and
         * divide; neither belongs inside one (mcu-hygiene section 7). What
         * remains under the lock is a compare and three stores.
         *
         * SYS_TIME_MSToCount divides by the SYS_TIME counter frequency, which
         * is only non-zero after SYS_TIME_Initialize. That is not a live
         * hazard here: the sole caller is an SCPI handler, so this cannot run
         * before SYS_Initialize has completed and the scheduler has started
         * -- and the driver's own poll arm already calls the same helper on
         * the same precondition. */
        const uint64_t nowCount = SYS_TIME_Counter64Get();
        const uint64_t minCount = (uint64_t)SYS_TIME_MSToCount(dObj->pollingIntervalMs);

        critState = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
        /* detectForceEver is the explicit first-call case: at boot the
         * counter is near zero, so "now - 0" would be a small number and an
         * unqualified compare would suppress the first force of a session.
         * After that the subtraction needs no wraparound reasoning -- the
         * 64-bit counter is monotonic and cannot wrap in any service life.
         * Were it ever to run backwards, the unsigned difference would be
         * enormous and the force would be ALLOWED, which is the safe
         * direction for a gate whose failure mode is refusing a present
         * card. */
        /* ⛔ #756 r6: OUR SAMPLE MAY BE STALE, and that is not the same hazard
         * as the clock running backwards.
         *
         * nowCount is sampled above, OUTSIDE this section (deliberately -- see
         * the note there). So a caller can be preempted between its sample and
         * this OSAL_CRIT_Enter while ANOTHER task publishes a newer
         * detectForceAt. When the first caller resumes, its nowCount is older
         * than the published timestamp, `nowCount - detectForceAt` UNDERFLOWS
         * to a huge unsigned value, the interval gate passes, and the result is
         * a second exclusive SPI4 detection back-to-back with the first --
         * exactly what pollingIntervalMs exists to prevent. It also assigns
         * detectForceAt = nowCount below, moving the timestamp BACKWARDS and
         * mis-gating the next caller too.
         *
         * The comment below argues that a backwards-running clock yields an
         * enormous difference and so fails safe. That argument is about the
         * CLOCK and it is still true; it does not cover cross-task sample
         * REORDERING, where the stale operand is the problem rather than the
         * counter.
         *
         * Refusing is lossless: detectForceAt being newer than our sample
         * means another caller has already published a force that has not been
         * consumed yet, so the poll this call wanted is already in flight. */
        if (dObj->detectForceEver && (nowCount < dObj->detectForceAt))
        {
            /* stale sample -- a newer force is already pending. Refuse, and
             * leave detectForceAt alone so it can never move backwards. */
        }
        else if ((dObj->detectForceEver == false) ||
            ((nowCount - dObj->detectForceAt) >= minCount))
        {
            dObj->detectForceAt   = nowCount;
            dObj->detectForceEver = true;
            /* The publish. Read-modify-write, and both SCPI tasks can reach
             * it, so it must be indivisible: a lost increment is a lost
             * request, which is the same wrongly-refused-card outcome as
             * failure (1) above. The FSM never writes this field, only reads
             * it, so one writer-side lock is sufficient. */
            dObj->detectForceReq++;
        }
        OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, critState);
    }
}

bool DRV_SDSPI_IsAttached (
    const DRV_HANDLE handle
)
{
    DRV_SDSPI_CLIENT_OBJ* clientObj = NULL;
    DRV_SDSPI_OBJ* dObj = NULL;
    bool isAttached = false;

    clientObj = lDRV_SDSPI_DriverHandleValidate (handle);

    if (clientObj != NULL)
    {
        dObj = (DRV_SDSPI_OBJ* )&gDrvSDSPIObj[clientObj->drvIndex];

        if (dObj->mediaState == SYS_MEDIA_ATTACHED)
        {
            isAttached = true;
        }
    }

    return isAttached;
}

bool DRV_SDSPI_IsWriteProtected( const DRV_HANDLE handle )
{
    DRV_SDSPI_CLIENT_OBJ* clientObj;
    DRV_SDSPI_OBJ* dObj;

    clientObj = lDRV_SDSPI_DriverHandleValidate (handle);
    if (clientObj == NULL)
    {
        return false;
    }

    dObj = (DRV_SDSPI_OBJ*)&gDrvSDSPIObj[clientObj->drvIndex];

    if (dObj->mediaState == SYS_MEDIA_DETACHED)
    {
        return false;
    }

    return (bool)dObj->isWriteProtected;
}

/* DAQiFi CUSTOM - Expose CID raw data for SD card identification.
 * Feature requested upstream: https://github.com/Microchip-MPLAB-Harmony/core/issues/49
 * If Harmony regenerates this file, re-apply this function or use the weak
 * fallback stub in SCPIStorageSD.c which returns false gracefully. */
bool DRV_SDSPI_GetCID(uint8_t* cidBuffer, size_t bufLen)
{
    if (cidBuffer == NULL || bufLen < 16U)
    {
        return false;
    }
    /* CID raw data is 16 bytes starting after the start token byte */
    (void) memcpy(cidBuffer, &gDrvSDSPICidData[0][1], 16);
    return true;
}
/* DAQiFi CUSTOM END */

/* MISRAC 2012 deviation block end */
