/*******************************************************************************
  SD Card (SPI) Driver Local Data Structures

  Company:
    Microchip Technology Inc.

  File Name:
    drv_sdspi_local.h

  Summary:
    SD Card (SPI) Driver local declarations, structures and function prototypes.

  Description:
    This file contains the SD Card (SPI) Driver's local declarations and definitions.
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

#ifndef DRV_SDSPI_LOCAL_H
#define DRV_SDSPI_LOCAL_H


// *****************************************************************************
// *****************************************************************************
// Section: File includes
// *****************************************************************************
// *****************************************************************************

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "configuration.h"
#include "driver/sdspi/drv_sdspi.h"
#include "driver/spi/drv_spi.h"   /* #567: DRV_SPI_TRANSFER_HANDLE (expectedXferHandle) */

/* #567 rework (Qodo #590): depth of the aborted-transfer ignore ring. */
#define DRV_SDSPI_ABORTED_XFER_SLOTS    (4U)

/* #1337: how long the driver holds still for a transfer that was RUNNING when
 * it was aborted, before failing requests instead. A transfer still running at
 * the #567 watchdog is already overdue by DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS. */
#define DRV_SDSPI_ABORT_DRAIN_MS        (100U)
#include "osal/osal.h"

// *****************************************************************************
// *****************************************************************************
// Section: Helper Macros
// *****************************************************************************
// *****************************************************************************
/* Helper macros for the driver */


// *****************************************************************************
/* SDCARD Driver Buffer Handle Macros

  Summary:
    SDCARD driver Buffer Handle Macros

  Description:
    Buffer handle related utility macros. SDCARD driver buffer handle is a
    combination of buffer token and the buffer object index. The buffertoken
    is a 16 bit number that is incremented for every new write or erase request
    and is used along with the buffer object index to generate a new buffer
    handle for every request.

  Remarks:
    None
*/

#define DRV_SDSPI_INDEX_MASK                      (0x000000FFU)
#define DRV_SDSPI_INSTANCE_MASK                   (0x0000FF00U)
#define DRV_SDSPI_TOKEN_MAX                       (0xFFFFU)

#define DRV_SDSPI_FLOATING_BUS_TIMEOUT            (1000)
/* R1b busy-wait ceiling: raised with the write timeout — A2/SDXC cards'
 * cache-commit pauses can exceed 100 ms between write bursts (diagnostic,
 * 2026-07-04; see WRITE_TIMEOUT note below). */
#define DRV_SDSPI_R1B_RESP_TIMEOUT                (500)

#define DRV_SDSPI_READ_TIMEOUT_IN_MS              (250)
/* 500 ms = SD spec worst-case write busy for SDXC-class cards (SDHC is
 * 250 ms). The Harmony default of 250 ms aborts mid-write on big/fast cards
 * whose internal garbage collection produces occasional long-busy events —
 * bench card wrote 2 GB flawlessly in a PC reader but died at 32 KB here
 * (2026-07-04). This is an abort ceiling, not a wait: healthy cards are
 * unaffected. */
#define DRV_SDSPI_WRITE_TIMEOUT_IN_MS             (500)

/* #567: hard timeout for the SPI bus-completion (DMA) waits. A single block
 * or command-byte DRV_SPI transfer completes in well under 1 ms; the only way
 * a bus-completion wait lasts this long is a LOST DMA completion callback,
 * which (pre-fix) parked the driver forever holding the SPI0 exclusive lock.
 * 500 ms is generous against any legitimate transfer + SD-task preemption,
 * and recovering a previously-permanent wedge in 500 ms is a large win. */
#define DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS          (500)

#define DRV_SDSPI_APP_CMD_RESP_TIMEOUT_IN_MS      (1000)
#define DRV_SDSPI_CSD_TOKEN_TIMEOUT_IN_MS         (1000)

#define DRV_SDSPI_COMMAND_RESPONSE_TRIES          (10)

/* #1235 r7: writeBlockCrc16 before a write's payload is armed. Any value but
 * 0xFFFF would do: only 0xFFFF (the resync's FF FF) is read as a CRC. */
#define DRV_SDSPI_CRC16_UNSET   0x0000U

/* #1217: what kind of write is in doubt (DRV_SDSPI_OBJ.writeInDoubt). A CMD24
 * is recorded in both SD:PROTect modes. A CMD25 exists only with CRC off (with
 * CRC on the driver does not issue one) and is ended differently: see
 * lDRV_SDSPI_WriteResyncEnd. */
#define DRV_SDSPI_WRITE_IN_DOUBT_NONE             (0U)
#define DRV_SDSPI_WRITE_IN_DOUBT_SINGLE           (1U)
#define DRV_SDSPI_WRITE_IN_DOUBT_MULTI            (2U)

/* #1217: how many times one write request re-sends a CMD24 whose write was
 * in doubt, after the resync, before it is reported as failed. Each attempt is
 * bounded by DRV_SDSPI_WRITE_TIMEOUT_IN_MS plus the #567 watchdog per
 * transfer, so a card that is truly gone costs at most a few seconds. */
#define DRV_SDSPI_WRITE_IN_DOUBT_RETRIES          (2U)

/* #1217: which busy wait a resync is in (DRV_SDSPI_OBJ.resyncStage). */
#define DRV_SDSPI_RESYNC_STAGE_BEFORE_BLOCK       (0U)
#define DRV_SDSPI_RESYNC_STAGE_AFTER_BLOCK        (1U)
/* CMD25 only: after the stop-tran token, waiting out the card's busy. */
#define DRV_SDSPI_RESYNC_STAGE_AFTER_STOP         (2U)
/* CMD25 only: the CMD12 that follows the stop-tran token went out; waiting
 * for its R1, which may come after up to eight 0xFF bytes (NCR). */
#define DRV_SDSPI_RESYNC_STAGE_CMD12_R1           (3U)
/* CMD25 only: CMD12's R1 is in; waiting out its busy (R1b). */
#define DRV_SDSPI_RESYNC_STAGE_AFTER_CMD12        (4U)
/* Reads allowed for CMD12's R1: NCR is at most eight bytes, plus margin. */
#define DRV_SDSPI_RESYNC_CMD12_R1_READS           (16U)

/* #1217: why the current request's last read/write attempt was abandoned
 * (DRV_SDSPI_OBJ.ioAbortCause), named in the re-send and failure log lines so
 * a field log says what abandons writes. Kept in step with gDrvSDSPIAbortName. */
#define DRV_SDSPI_ABORT_NONE                      (0U)
#define DRV_SDSPI_ABORT_XFER                      (1U) /* DRV_SPI reported a transfer error */
#define DRV_SDSPI_ABORT_XFER_TIMEOUT              (2U) /* #567 watchdog: completion never came */
#define DRV_SDSPI_ABORT_ADD                       (3U) /* DRV_SPI refused to queue a transfer */
#define DRV_SDSPI_ABORT_TIMER                     (4U) /* a SYS_TIME timer could not be started */
#define DRV_SDSPI_ABORT_R1                        (5U) /* the card answered the write command with an error R1 */
#define DRV_SDSPI_ABORT_CMD                       (6U) /* the write command did not complete (no R1, bus error, failed resync) */
#define DRV_SDSPI_ABORT_TOKEN                     (7U) /* no valid data-response token came back */
#define DRV_SDSPI_ABORT_BUSY                      (8U) /* the card stayed busy past DRV_SDSPI_WRITE_TIMEOUT_IN_MS */
#define DRV_SDSPI_ABORT_RELEASE                   (9U) /* DRV_SDSPI_ReleaseBus ended the request */
#define DRV_SDSPI_ABORT_REJECT                    (10U) /* the card rejected the block: CRC error or write error token */
#define DRV_SDSPI_ABORT_CAUSES                    (11U)

// *****************************************************************************
// *****************************************************************************
// Section: SD Card constants
// *****************************************************************************
// *****************************************************************************
/* Constants used by SD Card (SPI) Driver */

// *****************************************************************************
/* SD Card initial speed

  Summary:
    Initial speed of the SPI communication.

  Description:
    This macro holds the value of the initial communication speed with SD card.
    SD card only work at <=400kHz SPI frequency during initialization.

  Remarks:
    None.
*/

#define DRV_SDSPI_SPI_INITIAL_SPEED                        400000

/* #589 P1: detect-poll backoff (see detachedPollCount). */
#define DRV_SDSPI_DETECT_BACKOFF_AFTER_POLLS               (10U)
#define DRV_SDSPI_DETECT_BACKOFF_INTERVAL_MS               (5000U)


// *****************************************************************************
/* Count for 8 clock pulses

  Summary:
    Bytes count which should be passed to DRV_SPI_BufferReadAdd function to send
    8 clock pulses.

  Description:
    This macro holds the bytes count which should be passed to DRV_SPI_BufferReadAdd
    function to send 8 clock pulses. Sending one byte will send 8 clock pulses.


  Remarks:
    None.
*/

#define DRV_SDSPI_SEND_8_CLOCKS                                            1

// *****************************************************************************
/* No of bytes to be read for SD card CSD.

  Summary:
    Number of bytes to be read to get the SD card CSD.

  Description:
    This macro holds number of bytes to be read to get the SD card CSD.


  Remarks:
    None.
*/

#define DRV_SDSPI_CSD_READ_SIZE                                            20

// *****************************************************************************
/* No of bytes to be read for SD card CID.

  Summary:
    Number of bytes to be read to get the SD card CID.

  Description:
    This macro holds number of bytes to be read to get the SD card CID.


  Remarks:
    None.
*/
#define DRV_SDSPI_CID_READ_SIZE                                            20

// *****************************************************************************
/* SD card V2 device type.

  Summary:
    Holds the value to be checked against to state the device type is V2.

  Description:
    This macro holds value to be checked against to state the device type is V2.

  Remarks:
    None.
*/

#define DRV_SDSPI_CHECK_V2_DEVICE                        (0xC0U)


// *****************************************************************************
/* SD card sector size.

  Summary:
    Holds the SD card sector size.

  Description:
    This macro holds the SD card sector size.

  Remarks:
    None.
*/

#define DRV_SDSPI_MEDIA_BLOCK_SIZE                                         512


// *****************************************************************************
/* SD card transmit bit.

  Summary:
    Holds the SD card transmit bit position.

  Description:
    This macro holds the SD card transmit bit position.

  Remarks:
    None.
*/

#define DRV_SDSPI_TRANSMIT_SET                                        (0x40U)


// *****************************************************************************
/* Write response token bit mask.

  Summary:
    Bit mask to AND with the write token response byte from the media,

  Description:
    This macro holds the bit mask to AND with the write token response byte from
    the media to clear the don't care bits.

  Remarks:
    None.
*/

#define DRV_SDSPI_WRITE_RESPONSE_TOKEN_MASK                                (0x1FU)


// *****************************************************************************
/* SPI Bus floating

  Summary:
    This macro represents a floating SPI bus condition.

  Description:
    This macro represents a floating SPI bus condition.

  Remarks:
    None.
*/

#define DRV_SDSPI_MMC_FLOATING_BUS                                          (0xFFU)


// *****************************************************************************
/* SD card bad response

  Summary:
    This macro represents a bad SD card response byte.

  Description:
    This macro represents a bad SD card response byte.

  Remarks:
    None.
*/

#define DRV_SDSPI_MMC_BAD_RESPONSE          DRV_SDSPI_MMC_FLOATING_BUS


// *****************************************************************************
/* SD card start single block

  Summary:
    This macro represents an SD card start single data block token (used for
    single block writes).

  Description:
    This macro represents an SD card start single data block token (used for
    single block writes).

  Remarks:
    None.
*/

#define DRV_SDSPI_DATA_START_TOKEN                     (0xFEU)


// *****************************************************************************
/* SD card start multiple blocks

  Summary:
    This macro represents an SD card start multi-block data token (used for
    multi-block writes).

  Description:
    This macro represents an SD card start multi-block data token (used for
    multi-block writes).

  Remarks:
    None.
*/

#define DRV_SDSPI_DATA_START_MULTI_BLOCK_TOKEN         0xFC


// *****************************************************************************
/* SD card stop transmission

  Summary:
    This macro represents an SD card stop transmission token.  This is used when
    finishing a multi block write sequence.

  Description:
    This macro represents an SD card stop transmission token.  This is used when
    finishing a multi block write sequence.

  Remarks:
    None.
*/

#define DRV_SDSPI_DATA_STOP_TRAN_TOKEN                 0xFD


// *****************************************************************************
/* SD card data accepted token

  Summary:
    This macro represents an SD card data accepted token.

  Description:
    This macro represents an SD card data accepted token.

  Remarks:
    None.
*/

#define DRV_SDSPI_DATA_ACCEPTED                        (0x05U)


// *****************************************************************************
/* SD card R1 response end bit

  Summary:
    This macro holds a value to check R1 response end bit.

  Description:
    This macro holds a value to check R1 response end bit.

  Remarks:
    None.
*/

#define CMD_R1_END_BIT_SET                              (0x01U)


// *****************************************************************************
/* SD card initial packet size

  Summary:
    This macro holds SD card initial packet size.

  Description:
    This macro holds SD card initial packet size.

  Remarks:
    None.
*/

/* 3.11.1: one 0xFF with CS low, then the 6-byte command frame (its format:
   SD Physical Layer Simplified Specification v9.10, 7.3.1.1; the leading byte is
   ours, the spec does not require it). A card that misses the first
   clocks after CS falls then loses idle bits, not the frame's start bit; missing
   two, it found its start bit two bits late and parsed another command (CMD24
   as CMD32, CMD25 as CMD36), answered two bits late (R1 0xC0 / 0xC1). Linux
   mmc_spi_command_send sends the same leading all-ones byte. */
#define DRV_SDSPI_PACKET_SIZE                       7

/* 3.11.1: an R1 with only erase reset set. The card cleared an erase sequence
   (a CMD32 it parsed from a misframed command) and EXECUTED this command
   (v9.10, 4.3.5: "reset the erase sequence and execute the last command"). */
#define DRV_SDSPI_R1_ERASE_RESET                    (0x02U)


// *****************************************************************************
/* SD card Media initialization array size

  Summary:
    This macro holds SD card Media initialization array size.

  Description:
    This macro holds SD card Media initialization array size.

  Remarks:
    None.
*/

#define MEDIA_INIT_ARRAY_SIZE                           (10U)

// *****************************************************************************
/* Dummy Buffer for DMA Transfers

  Summary:
    This macro holds the size of the dummy buffer used during DMA transfers.

  Description:
    This macro holds the size of the dummy buffer used during DMA transfers.

  Remarks:
    None.
*/

#define DMA_DUMMY_BUFFER_SIZE                           512


#if defined (DRV_SDSPI_ENABLE_WRITE_PROTECT_CHECK)
    #define DRV_SDSPI_EnableWriteProtectCheck() true
#else
    #define DRV_SDSPI_EnableWriteProtectCheck() false
#endif

// *****************************************************************************
// *****************************************************************************
// Section: SD Card Enumerations
// *****************************************************************************
// *****************************************************************************

typedef enum {
    TASK_STATE_IDLE,

    TASK_STATE_CARD_STATUS,

    TASK_STATE_CARD_COMMAND,

} DRV_SDSPI_TASK_STATE;

typedef enum
{
    DRV_SDSPI_OPERATION_TYPE_READ,

    DRV_SDSPI_OPERATION_TYPE_WRITE,

} DRV_SDSPI_OPERATION_TYPE;

typedef enum
{
    DRV_SDSPI_TRANSFER_OBJ_IS_FREE,

    DRV_SDSPI_TRANSFER_OBJ_IS_IN_QUEUE,

    DRV_SDSPI_TRANSFER_OBJ_IS_PROCESSING,

} DRV_SDSPI_TRANSFER_OBJ_STATE;

typedef enum
{
    /* All data was transferred successfully. */

    DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS,

    DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE,

    /* There was an error while processing transfer request. */
    DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR,

} DRV_SDSPI_SPI_TRANSFER_STATUS;

typedef enum
{
    /* Open the SPI Driver instance */
    DRV_SDSPI_TASK_OPEN_SPI,

    DRV_SDSPI_TASK_START_POLLING_TIMER,

    DRV_SDSPI_TASK_WAIT_POLLING_TIMER_EXPIRE,

    /* A device is attached */
    DRV_SDSPI_TASK_CHECK_DEVICE,

    /* If the card is attached, initialize */
    DRV_SDSPI_TASK_MEDIA_INIT,

    /* Idle State  */
    DRV_SDSPI_TASK_IDLE

} DRV_SDSPI_TASK_STATES;

typedef enum
{
    /* A device is attached */
    DRV_SDSPI_BUFFER_IO_CHECK_DEVICE,

    /* Process queue for Read and write */
    DRV_SDSPI_TASK_PROCESS_QUEUE,

    /* Process read */
    DRV_SDSPI_TASK_PROCESS_READ,

    /* Process write */
    DRV_SDSPI_TASK_PROCESS_WRITE,

    /* Wait for the SPI transaction to complete. */
    DRV_SDSPI_TASK_SPI_STATUS,

    /* Read the start token from the SD card. */
    DRV_SDSPI_TASK_RD_SRT_TKN,

    /* Check if the token received is correct */
    DRV_SDSPI_TASK_RD_SRT_TKN_STATUS,

    /* Read 512 bytes of data from the SD card. */
    DRV_SDSPI_TASK_READ_DATA,

    /* Read 2 bytes of crc data from the sd card. */
    DRV_SDSPI_TASK_READ_CRC_BYTES,

    /* Check if read operation is complete. */
    DRV_SDSPI_TASK_READ_COMPLETE_CHECK,

    /* Send Stop tran command to terminate a multi block read operation. */
    DRV_SDSPI_TASK_READ_STOP_TRANSMISSION,

    /* Send 8 clock pulses */
    DRV_SDSPI_TASK_SEND_DUMMY_CLOCK_PULSES,

    /* Send write start token to the SD card. */
    DRV_SDSPI_TASK_WRITE_START_TOKEN,

    /* Write 512 bytes of data to the SD card. */
    DRV_SDSPI_TASK_WRITE_DATA,

    /* Write 2 bytes of CRC data for the write block. */
    DRV_SDSPI_TASK_WRITE_CRC_BYTES,

    /* Wait for the response token from the card. */
    DRV_SDSPI_TASK_WRITE_READ_RESP_TOKEN,

    /* Check if the response token received is correct. */
    DRV_SDSPI_TASK_WRITE_RESP_TOKEN_STATUS,

    /* Read the busy status from the card. */
    DRV_SDSPI_TASK_WR_CHK_BSY,

    /* Check if the card is still busy with programming of the data. */
    DRV_SDSPI_TASK_WR_CHK_BSY_STAT,

    /* Check if the write is complete. */
    DRV_SDSPI_TASK_WRITE_COMPLETE_CHECK,

    /* Send the stop transmission token for multi block writes. */
    DRV_SDSPI_TASK_WRITE_STOP_TRAN_TOKEN,


    /* Send 8 clock pulses post stop tran token. */
    DRV_SDSPI_TASK_WR_STP_TRN_DUMMY_PLS,

    /* Read the card busy status. */
    DRV_SDSPI_TASK_WR_STP_TRAN_CHK_BSY,

    /* Check if the card has come out of the busy status. */
    DRV_SDSPI_TASK_WR_STP_TRAN_BSY_STAT,

    /* SD card write is complete */
    DRV_SDSPI_TASK_PROCESS_NEXT,

    /* Something went wrong on read/write */
    DRV_SDSPI_TASK_READ_WRITE_ABORT

} DRV_SDSPI_BUFFER_IO_TASK_STATES;

typedef enum
{
    /* SD Card is attached from the system */
    DRV_SDSPI_IS_DETACHED,

    /* SD Card is attached to the system */
    DRV_SDSPI_IS_ATTACHED

}DRV_SDSPI_ATTACH;

typedef enum
{
    /* Command code to reset the SD card */
    CMD_VALUE_GO_IDLE_STATE = 0,

    /* Command code to initialize the SD card */
    CMD_VALUE_SEND_OP_COND  = 1,

    /* This macro defined the command code to check for sector addressing */
    CMD_VALUE_SEND_IF_COND  = 8,

    /* Command code to get the Card Specific Data */
    CMD_VALUE_SEND_CSD      = 9,

    /* Command code to get the Card Information */
    CMD_VALUE_SEND_CID      = 10,

    /* Command code to stop transmission during a multi-block read */
    CMD_VALUE_STOP_TRANSMISSION = 12,

    /* Command code to get the card status information */
    CMD_VALUE_SEND_STATUS       = 13,

    /* Command code to set the block length of the card */
    CMD_VALUE_SET_BLOCKLEN      = 16,

    /* Command code to read one block from the card */
    CMD_VALUE_READ_SINGLE_BLOCK  = 17,

    /* Command code to read multiple blocks from the card */
    CMD_VALUE_READ_MULTI_BLOCK   = 18,

    /* Command code to tell the media how many blocks to pre-erase
     (for faster multi-block writes to follow)
     Note: This is an "application specific" command.  This tells the media how
     many blocks to pre-erase for the subsequent WRITE_MULTI_BLOCK */
    CMD_VALUE_SET_WR_BLK_ERASE_COUNT =  23,

    /* Command code to write one block to the card */
    CMD_VALUE_WRITE_SINGLE_BLOCK  = 24,

    /* Command code to write multiple blocks to the card */
    CMD_VALUE_WRITE_MULTI_BLOCK   = 25,

    /* Command code to set the address of the start of an erase operation */
    CMD_VALUE_TAG_SECTOR_START    = 32,

    /* Command code to set the address of the end of an erase operation */
    CMD_VALUE_TAG_SECTOR_END      = 33,

    /* Command code to erase all previously selected blocks */
    CMD_VALUE_ERASE              =  38,

    /* Command code to initialise an SD card and provide the CSD register value.
    Note: this is an "application specific" command (specific to SD cards)
    and must be preceded by CMD_APP_CMD */
    CMD_VALUE_SD_SEND_OP_COND     = 41,

    /* Command code to begin application specific command inputs */
    CMD_VALUE_APP_CMD             = 55,

    /* Command code to get the OCR register information from the card */
    CMD_VALUE_READ_OCR            = 58,

    /* Command code to disable CRC checking */
    CMD_VALUE_CRC_ON_OFF          = 59,

}DRV_SDSPI_COMMAND_VALUE;

typedef enum
{
    /* R1 type response */
    RESPONSE_R1,

    /* R1b type response */
    RESPONSE_R1b,

    /* R2 type response */
    RESPONSE_R2,

    /* R3 type response */
    RESPONSE_R3,

    /* R7 type response */
    RESPONSE_R7

}DRV_SDSPI_RESPONSES;

typedef enum
{
    /* Index of in the CMD_GO_IDLE_STATE command 'Command array' */
    DRV_SDSPI_GO_IDLE_STATE,

    /* Index of in the CMD_SEND_OP_COND command 'Command array' */
    DRV_SDSPI_SEND_OP_COND,

    /* Index of in the CMD_SEND_IF_COND command 'Command array' */
    DRV_SDSPI_SEND_IF_COND,

    /* Index of in the CMD_SEND_CSD command 'Command array' */
    DRV_SDSPI_SEND_CSD,

    /* Index of in the CMD_SEND_CID command 'Command array' */
    DRV_SDSPI_SEND_CID,

    /* Index of in the CMD_STOP_TRANSMISSION command 'Command array' */
    DRV_SDSPI_STOP_TRANSMISSION,

    /* Index of in the CMD_SEND_STATUS command 'Command array' */
    DRV_SDSPI_SEND_STATUS,

    /* Index of in the CMD_SET_BLOCKLEN command 'Command array' */
    DRV_SDSPI_SET_BLOCKLEN,

    /* Index of in the CMD_READ_SINGLE_BLOCK command 'Command array' */
    DRV_SDSPI_READ_SINGLE_BLOCK,

    /* Index of in the CMD_READ_MULTI_BLOCK command 'Command array' */
    DRV_SDSPI_READ_MULTI_BLOCK,

    /* Index of in the CMD_WRITE_SINGLE_BLOCK command 'Command array' */
    DRV_SDSPI_WRITE_SINGLE_BLOCK,

    /* Index of in the CMD_WRITE_MULTI_BLOCK command 'Command array' */
    DRV_SDSPI_WRITE_MULTI_BLOCK,

    /* Index of in the CMD_TAG_SECTOR_START command 'Command array' */
    DRV_SDSPI_TAG_SECTOR_START,

    /* Index of in the CMD_TAG_SECTOR_END command 'Command array' */
    DRV_SDSPI_TAG_SECTOR_END,

    /* Index of in the CMD_ERASE command 'Command array' */
    DRV_SDSPI_ERASE,

    /* Index of in the CMD_APP_CMD command 'Command array' */
    DRV_SDSPI_APP_CMD,

    /* Index of in the CMD_READ_OCR command 'Command array' */
    DRV_SDSPI_READ_OCR,

    /* Index of in the CMD_CRC_ON_OFF command 'Command array' */
    DRV_SDSPI_CRC_ON_OFF,

    /* Index of in the CMD_SD_SEND_OP_COND command 'Command array' */
    DRV_SDSPI_SD_SEND_OP_COND,

    /* Index of in the CMD_SET_WR_BLK_ERASE_COUNT command 'Command array' */
    DRV_SDSPI_SET_WR_BLK_ERASE_COUNT

}DRV_SDSPI_COMMANDS;

typedef enum
{
    /* Normal SD Card */
    DRV_SDSPI_MODE_NORMAL,

    /* SDHC type Card */
    DRV_SDSPI_MODE_HC

}DRV_SDSPI_TYPE;

/* MISRA C-2012 Rule 5.2 deviated:2 Deviation record ID -  H3_MISRAC_2012_R_5_2_DR_1 */

typedef enum
{
    /* Initial state */
    DRV_SDSPI_CMD_DETECT_START_INIT,

    /* Check for the presence of the SD card */
    DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD,

    /* Reset the SD card */
    DRV_SDSPI_CMD_DETECT_RESET_SDCARD,

    /* Placeholder state until the MediaInitialize function indicates if the card
    is really present or not. */
    DRV_SDSPI_CMD_DETECT_WAIT_TRANSFER_COMPLETE,

    /* Check whether the card has been detached. */
    DRV_SDSPI_CMD_DETECT_CHK_FOR_DETCH,

    DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND,

    DRV_SDSPI_CMD_DETECT_CHK_FR_DETACH_RD_CID_DAT,

    DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT,

    DRV_SDSPI_CMD_DETECT_IDLE_STATE,

} DRV_SDSPI_CMD_DETECT_STATES;

/* MISRAC 2012 deviation block end */

typedef enum
{
    /* Frame the command packet and drive the CS low. */
    DRV_SDSPI_CMD_FRAME_PACKET,

    /* Send the framed command packet. */
    DRV_SDSPI_CMD_SEND_PACKET,
    /* DRV_SDSPI_STOP_TRANSMISSION command is a special case
       that requires an additional read. */
    DRV_SDSPI_CMD_CHECK_SPL_CASE,

    /* Check whether the command processing is complete */
    DRV_SDSPI_CMD_CHECK_TRANSFER_COMPLETE,

    /* Act as per the expected response type for the command */
    DRV_SDSPI_CMD_CHECK_RESP_TYPE,

    /* Switch to this when the response type is R2 */
    DRV_SDSPI_CMD_HANDLE_R2_RESPONSE,

    /* Switch to this when the response type is R7 */
    DRV_SDSPI_CMD_HANDLE_R7_RESPONSE,

    /* Read back the data until the card is not busy */
    DRV_SDSPI_CMD_R1B_READ_BACK,

    /* Check for command execution completion */
    DRV_SDSPI_CMD_EXEC_CHECK_COMPLETION,

    /* Temporary state */
    DRV_SDSPI_CMD_CONFIRM_COMPLETE,

    DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR,

    /* Error state */
    DRV_SDSPI_CMD_EXEC_ERROR,

    /* Command execution is complete */
    DRV_SDSPI_CMD_EXEC_IS_COMPLETE,

    /* #1217: ending a write in doubt before any command is sent. See
       lDRV_SDSPI_WriteResyncTasks. */
    DRV_SDSPI_CMD_RESYNC_START,
    DRV_SDSPI_CMD_RESYNC_FLUSH,
    DRV_SDSPI_CMD_RESYNC_BUSY_CHECK,
    DRV_SDSPI_CMD_RESYNC_STOP,

}DRV_SDSPI_CMD_STATES;

typedef enum
{
    /* Keep the CS high */
    DRV_SDSPI_INIT_CHIP_DESELECT,

    /* Card ramp up time. Issue clock cycles. */
    DRV_SDSPI_INIT_RAMP_TIME,

    /* Check if the card is ramped up */
    DRV_SDSPI_INIT_RAMP_TIME_STATUS,

    /* Enable the CS */
    DRV_SDSPI_INIT_CHIP_SELECT,

    /* Reset the SD Card using CMD0 */
    DRV_SDSPI_INIT_RESET_SDCARD,

    /* Check the card's interface condition */
    DRV_SDSPI_INIT_CHK_IFACE_CONDITION,

    /* Send OCR to expand the ACMD41 */
    DRV_SDSPI_INIT_READ_OCR_REGISTER,

    /* Send APP CMD */
    DRV_SDSPI_INIT_SEND_APP_CMD,

    /* Send APP CMD ACMD41 to check if the card's internal init is done */
    DRV_SDSPI_INIT_SEND_ACMD41,

    /* Read the Card's Operating Conditions Register */
    DRV_SDSPI_INIT_READ_OCR,

    /* Card's internal init is complete. Increase the SPI frequency. */
    DRV_SDSPI_INIT_INCR_CLK_SPD,

    /* Wait for the dummy read done in the INCR_CLOCK_SPEED state to complete. */
    DRV_SDSPI_INIT_INCR_CLK_SPD_STAT,

    /* Issue command to read the card's Card Specific Data register */
    DRV_SDSPI_INIT_READ_CSD,

    /* Read the CSD data */
    DRV_SDSPI_INIT_READ_CSD_DATA,

    /* Read the CSD data token */
    DRV_SDSPI_INIT_RD_CSD_DAT_TKN,

    /* Read the CSD data token */
    DRV_SDSPI_INIT_RD_CSD_DAT_TKN_STAT,

    /* Process the CSD register data */
    DRV_SDSPI_INIT_PROCESS_CSD,

    /* Issue command to read the card's Card Identification Data register */
    DRV_SDSPI_INIT_READ_CID,

    /* Read the CID data */
    DRV_SDSPI_INIT_READ_CID_DATA,

    /* Process the CID register data */
    DRV_SDSPI_INIT_PROCESS_CID,

    /* Issue command to turn on the CRC */
    DRV_SDSPI_INIT_TURN_ON_CRC,

    /* Set the block length of the card */
    DRV_SDSPI_INIT_SET_BLOCKLEN,

    /* SD Card Init is done */
    DRV_SDSPI_INIT_SD_INIT_DONE,

    /* Error initializing the SD card */
    DRV_SDSPI_INIT_ERROR

} DRV_SDSPI_INIT_STATE;

typedef struct
{
    /* Command code */
    DRV_SDSPI_COMMAND_VALUE      commandCode;

    /* Response type */
    DRV_SDSPI_RESPONSES         responseType;

    /* Response Length */
    uint32_t                    responseLength;

} DRV_SDSPI_CMD_OBJ;

/* MISRA C-2012 Rule 6.1 deviated:5 Deviation record ID -  H3_MISRAC_2012_R_6_1_DR_1 */

typedef union
{
    /* This structure allows array-style access of command bytes */
    struct
    {
        uint8_t field[7];
    };

    /* This structure allows byte-wise access of packet command bytes */
    struct
    {
        /* The CRC byte */
        uint8_t crc;

        /* Filler space (since bitwise declarations can't
         cross a uint32_t boundary) */
        uint8_t c32filler[3];

        /* Address byte 0 */
        uint8_t address0;

        /* Address byte 1 */
        uint8_t address1;

        /* Address byte 2 */
        uint8_t address2;

        /* Address byte 3 */
        uint8_t address3;

        /* Command code byte */
        uint8_t cmd;
    };

    /* This structure allows bitwise access to elements of the command bytes */
    struct
    {
        /* Packet end bit */
        uint8_t  endBit:1;

        /* CRC value */
        uint8_t  crc7:7;

        /* Address */
        uint32_t    address;

        /* Command code */
        uint8_t  cmdIndex:6;

        /* Transmit bit */
        uint8_t  transmitBit:1;

        /* Packet start bit */
        uint8_t  startBit:1;
    };
} DRV_SDSPI_CMD_PACKET;

/* MISRAC 2012 deviation block end */

typedef union
{
    /* Byte-wise access */
    uint8_t byte;

    /* This structure allows bitwise access of the response */
    struct
    {
        /* Card is in idle state */
        unsigned inIdleState:1;

        /* Erase reset flag */
        unsigned eraseReset:1;

        /* Illegal command flag */
        unsigned illegalCommand:1;

        /* CRC error flag */
        unsigned crcError:1;

        /* Erase sequence error flag */
        unsigned eraseSequenceError:1;

        /* Address error flag */
        unsigned addressError:1;

        /* Parameter flag */
        unsigned parameterError:1;

        /* Unused bit 7 */
        unsigned unusedB7:1;
    };

} DRV_SDSPI_RESPONSE_1;

typedef union
{
    /* Get both the bytes */
    uint16_t word;

    struct
    {
        /* Byte-wise access */
        uint8_t      byte0;
        uint8_t      byte1;
    };
    struct
    {
        /* Card is in idle state */
        unsigned inIdleState:1;

        /* Erase reset flag */
        unsigned eraseReset:1;

        /* Illegal command flag */
        unsigned illegalCommand:1;

        /* CRC error flag */
        unsigned crcError:1;

        /* Erase sequence error flag */
        unsigned eraseSequenceError:1;

        /* Address error flag */
        unsigned addressError:1;

        /* Parameter error flag */
        unsigned parameterError:1;

        /* Un-used bit */
        unsigned unusedB7:1;

        /* Card is locked? */
        unsigned cardIsLocked:1;

        /* WP erase skip| lock/unlock command failed */
        unsigned wpEraseSkipLockFail:1;

        /* Error */
        unsigned error:1;

        /* CC error */
        unsigned ccError:1;

        /* Card ECC fail */
        unsigned cardEccFail:1;

        /* WP violation */
        unsigned wpViolation:1;

        /* Erase parameter */
        unsigned eraseParam:1;

        /* out of range or CSD over write */
        unsigned outrangeCsdOverWrite:1;
    };

} DRV_SDSPI_RESPONSE_2;

typedef union
{
    struct
    {
        uint8_t byteR1;

        /* OCR register */
        union
        {
            /* OCR register */
            uint32_t ocrRegister;

            /* OCR register in bytes */
            struct
            {
                uint8_t ocrRegisterByte0;
                uint8_t ocrRegisterByte1;
                uint8_t ocrRegisterByte2;
                uint8_t ocrRegisterByte3;
            };
        }argument;

    } bytewise;
    /* This structure allows bitwise access of the response */
    struct
    {
        struct
        {
        /* Card is in idle state */
        unsigned inIdleState:1;

        /* Erase reset flag */
        unsigned eraseReset:1;

        /* Illegal command flag */
        unsigned illegalCommand:1;

        /* CRC error flag */
        unsigned crcError:1;

        /* Erase sequence error flag */
        unsigned eraseSequenceError:1;

        /* Address error flag */
        unsigned addressError:1;

        /* Parameter error flag */
        unsigned parameterError:1;

        /* un-used bit B7 */
        unsigned unusedB7:1;

        }bits;

        /* Read the complete register */
        uint32_t ocrRegister;

    } bitwise;

} DRV_SDSPI_RESPONSE_7;

typedef union
{
    /* SD Card response 1 */
    DRV_SDSPI_RESPONSE_1  response1;

    /* SD Card response 2 */
    DRV_SDSPI_RESPONSE_2  response2;

    /* SD Card response 7 */
    DRV_SDSPI_RESPONSE_7  response7;

}DRV_SDSPI_RESPONSE_PACKETS;

typedef union
{
    struct
    {
        /* Access 32 bit format 1st */
        uint32_t access32_0;

        /* Access 32 bit format 2nd */
        uint32_t access32_1;

        /* Access 32 bit format 3rd */
        uint32_t access32_2;

        /* Access 32 bit format 4th */
        uint32_t access32_3;
    };
    struct
    {
        /* Access as bytes */
        uint8_t byte[16];
    };

    struct
    {
        /* Un used bit */
        unsigned unUsed           :1;

        /* Crc */
        unsigned crc                :7;

        /* Ecc */
        unsigned ecc                :2;

        /* File format */
        unsigned fileFormat        :2;

        /* temporary write protection */
        unsigned tempWriteProtect  :1;

        /* Permanent write protection */
        unsigned permanantWriteProtect :1;

        /* Copy flag */
        unsigned copyFlag           :1;

        /* File format group */
        unsigned fileFormatGroup    :1;

        /* Reserved bits */
        unsigned reserved_1         :5;

        /* Partial blocks for write allowed */
        unsigned writeBlockPartial   :1;

        /* Max. write data block length high */
        unsigned writeBlockLenHigh    :2;

        /* Max. write data block length low */
        unsigned writeBlockLenLow     :2;

        /* write speed factor */
        unsigned writeSpeedFactor     :3;

        /* default Ecc */
        unsigned defaultEcc            :2;

        /* Write protect group enable */
        unsigned writeProtectGrpEnable :1;

        /* Write protect group size */
        unsigned writeProtectGrpSize   :5;

        /* Erase sector size low */
        unsigned eraseSectorSizeLow   :3;

        /* Erase sector size high */
        unsigned eraseSectorSizeHigh   :2;

        /* Sector size */
        unsigned sectorSize        :5;

        /* TODO  erase single block enable??*/
        /* Device size multiplier low */
        unsigned deviceSizeMultiLow      :1;

        /* Device size multiplier high */
        unsigned deviceSizeMultiHigh      :2;

        /* Max. write current @VDD max */
        unsigned vddWriteCurrentMax     :3;

        /* max. write current @VDD min */
        unsigned vddWriteCurrentMin      :3;

        /* max. read current @VDD max */
        unsigned vddReadCurrentMax     :3;

        /* max. read current @VDD min */
        unsigned vddReadCurrentMin     :3;

        /* device size low */
        unsigned deviceSizeLow         :2;

        /* device size high */
        unsigned deviceSizeHigh        :8;

        /* device size upper */
        unsigned deviceSizeUp          :2;

        /* reserved bits */
        unsigned reserved2             :2;

        /* DSR implemented */
        unsigned dsrImplemented        :1;

        /* Read block misalignment */
        unsigned readBlockMissAllign  :1;

        /* Write block misalignment */
        unsigned writeBlockMissAllign :1;

        /* Partial blocks for read allowed */
        unsigned partialBlockRead     :1;

        /* Max. read data block length */
        unsigned readDataBlockMax     :4;

        /* Card command classes low */
        unsigned cardCmdClassesLow    :4;

        /* Card command classes high */
        unsigned cardCmdClassesHigh   :8;

        /* max. data transfer rate */
        unsigned maxDataTrasferRate   :8;

        /* Data read access-time-2 in clock cycles (NSAC*100) */
        unsigned dataReadTime2Clocks   :8;

        /* data read access-time-1 */
        unsigned dataReadTime1Clocks   :8;

        /* Reserved bits */
        unsigned reserved3             :2;

        /* Specification version */
        unsigned specVersion           :4;

        /* CSD structure */
        unsigned csdStructure         :2;
    };

} DRV_SDSPI_CSD;

typedef union
{
    struct
    {
        /* Access 32 bit format 1st */
        uint32_t access32_0;

        /* Access 32 bit format 2nd */
        uint32_t access32_1;

        /* Access 32 bit format 3rd */
        uint32_t access32_2;

        /* Access 32 bit format 4th */
        uint32_t access32_3;
    };
    struct
    {
        uint8_t byte[16];
    };
    struct
    {
        /* Unused bit */
        unsigned    notUsed            :1;

        /* Crc */
        unsigned    crc                 :7;

        /* Manufacturing date */
        unsigned    mnufacturingDate    :8;

        /* Product serial number */
        uint32_t       serialNumber;

        /* Product revision */
        unsigned    revision            :8;

        /* Product name */
        char        name[6];

        /* OEM Application ID */
        uint16_t        oemId;

        /* Manufacturer ID */
        unsigned    manufacturerId     :8;
    };
} DRV_SDSPI_CID;

typedef struct DRV_SDSPI_CLIENT_OBJ_STRUCT_T
{
    /* Save the index while opening the driver */
    SYS_MODULE_INDEX                                drvIndex;

    /* Flag to indicate in use  */
    bool                                            inUse;

    /* The intent with which the client was opened */
    DRV_IO_INTENT                                   intent;

    /* Client specific event handler */
    DRV_SDSPI_EVENT_HANDLER                         eventHandler;

    /* Client specific context */
    uintptr_t                                       context;

    /* Client handle assigned to this client object when it was opened */
    DRV_HANDLE                                      clientHandle;

} DRV_SDSPI_CLIENT_OBJ;

typedef struct DRV_SDSPI_BUFFER_OBJ
{
    bool                                            inUse;

    /* Handle to the client that owns this buffer object */
    DRV_HANDLE                                      clientHandle;

    /* Present status of this command */
    DRV_SDSPI_COMMAND_STATUS                        status;

    /* Current command handle of this buffer object */
    DRV_SDSPI_COMMAND_HANDLE                        commandHandle;

    /* Pointer to the source/destination buffer */
    uint8_t*                                        buffer;

    /* Sector start address */
    uint32_t                                        blockStart;

    /* Number of sectors  */
    uint32_t                                        nBlocks;

    uint8_t                                         command;

    /* Operation type - read/write */
    DRV_SDSPI_OPERATION_TYPE                        opType;

    /* #1337: this request's place in submission order (DRV_SDSPI_SetupXfer). */
    uint32_t                                        seq;

    /* Pointer to the next buffer in the queue */
    struct DRV_SDSPI_BUFFER_OBJ*                    next;

}DRV_SDSPI_BUFFER_OBJ;

typedef struct
{
    /* Flag to indicate that the driver object is in use  */
    bool                                            inUse;

    /* Flag to indicate that SD Card is being used in exclusive access mode */
    bool                                            isExclusive;

    /* The status of the driver */
    SYS_STATUS                                      status;

    /* Memory pool for Client Objects */
    uintptr_t                                       clientObjPool;

    /* Number of active clients */
    size_t                                          nClients;

    /* Maximum number of clients */
    size_t                                          numClients;

    /* Instance specific token counter used to generate unique client/transfer handles */
    uint16_t                                        sdspiTokenCount;

    /* Flag to track the status of the command response timer */
    bool                                            cmdRespTmrFlag;

    /* Flag to track the status of the read write transaction timer */
    bool                                            timerFlag;

    /* Handle to the timer used for read/write transaction timeouts. */
    SYS_TIME_HANDLE                                 timerHandle;

    /* Handle to the timer used for command timeouts */
    SYS_TIME_HANDLE                                 cmdRespTmrHandle;

    /* Handle to the timer used for command timeouts */
    SYS_TIME_HANDLE                                 cardPollingTmrHandle;

    /* Timer command state. */
    volatile bool                                   cmdRespTmrExpired;

    volatile bool                                   timerExpired;

    volatile bool                                   cardPollingTimerExpired;

    /* #567: dedicated timer for the SPI bus-completion (DMA) wait. Kept
     * separate from timerHandle/timerFlag/timerExpired because the shared
     * read/write timer is concurrently armed by the write-stop busy-token
     * poll while DRV_SDSPI_TASK_SPI_STATUS waits for that poll's SPI read to
     * complete — reusing it would corrupt the 250 ms busy-token budget. */
    bool                                            spiXferTimerFlag;
    SYS_TIME_HANDLE                                 spiXferTimerHandle;
    volatile bool                                   spiXferTimerExpired;

    /* #567 rework: handle of the most recently submitted SPI transfer.
     * Recorded per submit; read ONLY by the watchdog abort paths (task
     * context, ≥500 ms after submit) to note which transfer they aborted.
     * The completion callback must NOT gate on this — short transfers
     * complete from ISR context before the post-submit store executes,
     * which is the race that broke SD detection (bisected to #567/#578). */
    DRV_SPI_TRANSFER_HANDLE                         expectedXferHandle;

    /* #567 rework: handles of transfers a watchdog aborted (Qodo #590: a
     * ring, not a single slot, so back-to-back aborts can't evict an entry
     * whose late completion is still in flight). The completion callback
     * ignores a matching late completion once (then clears the slot) so a
     * timed-out transfer can't falsely complete a later one — the protection
     * #567's original always-on guard was after. #1217: an entry exists only
     * while DRV_SPI still holds its transfer -- it is recorded only if the
     * transfer is pending, and every SD submit first prunes entries whose
     * transfer DRV_SPI has freed (DRV_SDSPI_AbortedXferRecord,
     * DRV_SDSPI_AbortedXferPending). A stale entry swallowed the completion of a
     * later transfer that reused its handle value.
     * Cross-context notes: slots are 32-bit (atomic on PIC32MZ); the task-side
     * writes run under OSAL_CRIT_TYPE_HIGH, which masks the DMA completion ISR
     * that reads them; every path crosses opaque call boundaries -- per the
     * project atomicity rules and the #578 precedent, no volatile. */
    DRV_SPI_TRANSFER_HANDLE                         abortedXferHandles[DRV_SDSPI_ABORTED_XFER_SLOTS];
    uint8_t                                         abortedXferIdx;

    /* Flag to indicate if the device is Standard Speed or High Speed */
    uint8_t                                         sdHcHost;

    /* Counter to keep track of retries to get command's response from the SD Card */
    uint8_t                                         ncrTries;

    /* #1217: DRV_SDSPI_WRITE_IN_DOUBT_*. Set before every CMD24 and CMD25 is
       sent, cleared only when the card has
       provably left the data phase. Survives an abort, DRV_SDSPI_ReleaseBus
       and the detect FSM. Only touched under transferMutex on the SD task.

       The #1217 fields are placed in existing alignment holes where one exists
       (this one, writeBlockCrc16, the three after detectForceEver, and
       resyncFlushLeft); the rest grew gDrvSDSPIObj from 264 to 280 bytes
       (linker map, 2026-11-09). BSS growth has to be paid for by trimming the
       streaming pool, see docs/MEMORY_ARCHITECTURE.md. */
    uint8_t                                         writeInDoubt;

    /* Pointer to the buffer used during sending commands and receiving responses
    on the SPI bus */
    uint8_t*                                        pCmdResp;

    /* Pointer to the buffer used to send dummy clock pulses on the SPI bus */
    uint8_t*                                        pClkPulseData;

    /* Pointer to the CSD data of the SD Card */
    uint8_t*                                        pCsdData;

    /* Pointer to the CID data of the SD Card */
    uint8_t*                                        pCidData;

    /* Speed at which SD card communication should happen */
    uint32_t                                        sdcardSpeedHz;

    /* #1255: this driver's own depth on the (recursive) DRV_SPI exclusive
     * lock, whether DRV_SPI is holding SD CS low for the current request, and
     * how often the 0xFF clocked after raising CS did not complete in time,
     * and how many requests ran without the hold because an earlier request's
     * transfer was still queued. */
    uint8_t                                         csLockDepth;
    volatile bool                                   csHeld;   /* read by the SPI event handler (ISR) */
    uint32_t                                        csTrailTimeouts;
    uint32_t                                        csHoldSkips;

    uint32_t                                        pollingIntervalMs;

    /* Number of sectors in the SD card */
    uint32_t                                        discCapacity;

    /* Flags to track the device presence/absence */
    DRV_SDSPI_ATTACH                                isAttached;

    /* Flag to indicate the SD Card last attached status */
    DRV_SDSPI_ATTACH                                isAttachedLastStatus;

    /* #589 P1: consecutive card-absent detect polls (saturating). After
       DRV_SDSPI_DETECT_BACKOFF_AFTER_POLLS misses the poll interval stretches
       to DRV_SDSPI_DETECT_BACKOFF_INTERVAL_MS - an empty slot stops costing
       the shared bus a CMD exchange every second (WiFi shares SPI4). Reset on
       attach or via DRV_SDSPI_DetectPollKick (SD manager activity).

       Cross-context note (#756): the saturating increment in
       DRV_SDSPI_TASK_WAIT_POLLING_TIMER_EXPIRE is a read-modify-write on the
       SD task (priority 5), and DRV_SDSPI_DetectPollKick's `= 0` runs on an
       SCPI task -- the USB one at priority 7, which preempts the SD task at
       any instruction. That increment therefore takes a critical section; the
       plain `= 0` stores do not (an aligned 16-bit store is atomic on
       PIC32MZ, mcu-hygiene section 3). */
    uint16_t                                        detachedPollCount;

    /* #1217: CRC16 of the block being written, between its data and CRC phases.
     * #1235 r7: DRV_SDSPI_CRC16_UNSET until this write's payload is armed. */
    uint16_t                                        writeBlockCrc16;

    /* #756: FORCED detect-poll request/acknowledge pair.
       DRV_SDSPI_DetectPollExpireNow (whichever task dispatched the SCPI
       command) bumps detectForceReq; the detect FSM copies the value it
       observed into detectForceAck. "A force is pending" is therefore
       `req != ack` -- an EDGE that only the consumer retires -- rather than a
       level any other code path may reset. That distinction is the point: the
       arm path (DRV_SDSPI_CardDetectPollingTimerStart) legitimately clears
       cardPollingTimerExpired on every cadence re-arm, so a force published
       through THAT flag could be, and was, silently swallowed.

       Widths and contexts: both are uint32_t, i.e. a single aligned 32-bit
       load/store, atomic on PIC32MZ. detectForceReq is written from more than
       one task (USB SCPI at priority 7, WiFi/TCP SCPI at 2) and its `++` is a
       read-modify-write, so every write is made under OSAL_CRIT_TYPE_HIGH; it
       is read by the detect FSM, hence volatile. detectForceAck is read and
       written ONLY inside lDRV_SDSPI_AttachDetachTasks, whose whole body runs
       under dObj->transferMutex, so it needs neither a critical section nor
       volatile (mcu-hygiene section 3: do not add volatile speculatively). */
    volatile uint32_t                               detectForceReq;
    uint32_t                                        detectForceAck;

    /* #756 rate limit: the CORETIMER count at which the last forced expiry
       was published, and whether one has ever been published -- detectForceAt
       is meaningless until then, because boot-time counts are near zero and
       an unqualified "now - 0" would suppress the first force of a session.

       64-bit deliberately. SYS_TIME is clocked by the CORETIMER at
       DAQIFI_CORE_TIMER_HZ = SYSCLK/2 (126 MHz at the 252 MHz build, 100 MHz
       at 200 -- clock_config.h), so SYS_TIME_CounterGet()'s 32-bit view of
       the same counter wraps every ~34-43 s. That would alias a
       several-minute gap into "a few hundred ms ago" and suppress a
       legitimate force; SYS_TIME_Counter64Get() cannot wrap in any service
       life and nothing in this firmware calls SYS_TIME_CounterSet, so it is
       strictly monotonic. A 64-bit access is never atomic on PIC32MZ
       (mcu-hygiene section 3), so both fields are read and written only
       inside the same OSAL_CRIT_TYPE_HIGH section as detectForceReq. */
    uint64_t                                        detectForceAt;
    bool                                            detectForceEver;

    /* #1217: lDRV_SDSPI_WriteResyncTasks's working state. */
    uint8_t                                         resyncStage;
    uint8_t                                         resyncIdleReads;
    uint8_t                                         resyncToken;

    /* Flag indicating the presence of the SD Card */
    SYS_MEDIA_STATUS                                mediaState;

    /* Write protect state */
    uint8_t                                         isWriteProtected;

    /* #1217: CMD24 re-sends spent on the current request after a write in
       doubt; reset when a request starts. Sits in the alignment hole before
       resyncFlushLeft, so it costs no RAM. */
    uint8_t                                         writeInDoubtRetries;

    /* #1217: 0xFF bytes still to clock in the resync's flush. */
    uint16_t                                        resyncFlushLeft;

    /* SD card type, will be updated by initialization function */
    DRV_SDSPI_TYPE                                  sdCardType;

    /* Size of buffer objects queue */
    uint32_t                                        bufferObjPoolSize;

    /* Pointer to the buffer pool */
    uintptr_t                                       bufferObjPool;

    /* Linked list of buffer objects */
    uintptr_t                                       bufferObjList;

    /* SPI Driver Instance used by the SDSPI driver */
    uint32_t                                        spiDrvIndex;

    DRV_HANDLE                                      spiDrvHandle;


    SYS_PORT_PIN                                    chipSelectPin;

    SYS_PORT_PIN                                    writeProtectPin;

    volatile DRV_SDSPI_SPI_TRANSFER_STATUS          spiTransferStatus;

    /* This variable holds the current state of the DRV_SDSPI_Task */
    DRV_SDSPI_TASK_STATES                           taskState;

    DRV_SDSPI_BUFFER_IO_TASK_STATES                 nextTaskState;

    /* This variable holds the current state of the DRV_SDSPI_Task */
    DRV_SDSPI_BUFFER_IO_TASK_STATES                 taskBufferIOState;

    /* Different stages of initialization */
    DRV_SDSPI_CMD_DETECT_STATES                     cmdDetectState;

    /* Different states in sending a command */
    DRV_SDSPI_CMD_STATES                            cmdState;

    /* Different stages in media initialization */
    DRV_SDSPI_INIT_STATE                            mediaInitState;

    /* SDCARD driver state: Command/status/idle states */
    DRV_SDSPI_TASK_STATE                           sdState;

    /* Tracks the command response */
    DRV_SDSPI_RESPONSE_PACKETS                      cmdResponse;

    /* Mutex to protect access to SDCard */
    OSAL_MUTEX_DECLARE(transferMutex);

    /* Mutex to protect access to the client object pool */
    OSAL_MUTEX_DECLARE(clientMutex);

    /* SDCARD driver geometry object */
    SYS_MEDIA_GEOMETRY                              mediaGeometryObj;

    /* SDCARD driver media geomtery table. */
    SYS_MEDIA_REGION_GEOMETRY                       mediaGeometryTable[3];

    /* #1217: observability, reported by SYST:STOR:SD:INFO?. crcEnabled is
       set when the card accepts CMD59 and cleared at the start of every media
       init; resyncCount counts writes in doubt that were resynced, i.e. how
       often the protection actually fired since boot. */
    bool                                            crcEnabled;

    /* #1217: DRV_SDSPI_ABORT_*, see there. Sits in the alignment hole after
       crcEnabled, so it costs no RAM (gDrvSDSPIObj stays 280 B, linker map). */
    uint8_t                                         ioAbortCause;
    /* #1217: blocks of the current CMD25 attempt that got past their busy. A
       re-send rewinds by this many and writes the whole request again. A
       request is bounded by its buffer, which is in RAM (< 1024 blocks), so
       16 bits cannot overflow. Fills the rest of the alignment hole after
       crcEnabled, so it costs no RAM either. */
    uint16_t                                        cmd25BlocksDone;
    uint32_t                                        resyncCount;
    /* #1217: SD:PROTect. Read only at media init (DRV_SDSPI_INIT_TURN_ON_CRC);
     * crcEnabled is what the card actually runs with. */
    bool                                            crcRequested;
    /* Set by DRV_SDSPI_SetCrcMode from another task; consumed by the detect
     * verdict in DRV_SDSPI_Tasks, which then re-runs media init. */
    volatile bool                                   reinitRequested;
    /* #1422: SYST:STOR:SD:FAILNext 3. Set by DRV_SDSPI_RequestDetach from the
     * SD task; consumed by the detect verdict in DRV_SDSPI_Tasks exactly like
     * reinitRequested (quiet driver, attached card), which then reports the
     * card detached and holds it so for detachHoldMs: no detect command is
     * sent until the hold ends. Not touched by media init. */
    volatile bool                                   detachRequested;
    volatile uint32_t                               detachHoldMs;
    bool                                            detachHoldActive;
    uint64_t                                        detachHoldStart;

    /* #1235: a CMD24 in doubt, as lDRV_SDSPI_CommandSend sent it: whether the
     * card was checking CRC (crcEnabled then; crcEnabled itself is cleared at
     * the start of a media init, before the resync that init's CMD0 runs) and
     * the block number it addressed (byte addresses of standard-capacity cards
     * converted). lDRV_SDSPI_WriteResyncRecordAcceptance uses them when the card
     * ACCEPTED the resync's block, which then counts in resyncFillerCount
     * (saturating). Unlike r1-r4 there is no "pending" flag: a token left
     * unread is found by the scan of the next resync's first transfer, and by
     * the inherited scan of whatever an aborted transfer left in the buffer
     * (resyncRx* below). Size: sizeof(DRV_SDSPI_OBJ) was 296 B on target before
     * #1235 (XC32 v4.60, offsetof probe, 2026-11-23); r5 adds 5 bytes of flags,
     * not re-measured with XC32 (one instance, so at most a word). */
    bool                                            writeInDoubtCrc;
    uint8_t                                         resyncFillerCount;
    uint32_t                                        writeInDoubtBlock;

    /* #1235 r5 (buffer reuse): what the LAST resync transfer was going to put in
     * pCmdResp, recorded when it was armed (lDRV_SDSPI_WriteResyncRxReset), so
     * that whoever reuses the buffer next can first look at what that transfer
     * left there, however it ended. resyncRxLen bytes are scanned (0 = none),
     * resyncRxShaped says token-shaped bytes only, resyncRxUnscanned that no
     * scan has consumed them yet, resyncRxLate that the transfer was ABORTED
     * while DRV_SPI still held it, so more bytes can land after any scan.
     * writeInDoubtBlockSent: the CMD24 in doubt got its whole block, payload
     * AND CRC, clocked to the card (r5 attribution): a token after that is the
     * original write's data response, not a filler's. */
    uint8_t                                         resyncRxLen;
    bool                                            resyncRxShaped;
    bool                                            resyncRxUnscanned;
    bool                                            resyncRxLate;
    bool                                            writeInDoubtBlockSent;
    /* r6: the in-doubt CMD24's 512-byte payload transfer COMPLETED (observed).
     * With writeInDoubtBlockSent still false the CRC is unconfirmed, and a token
     * is of ambiguous origin: not counted as filler. */
    bool                                            writeInDoubtPayloadClocked;

    /* #1337: an aborted transfer keeps its buffer until DRV_SPI lets go of it.
     *
     * submitSeq is the last sequence number DRV_SDSPI_SetupXfer gave a request.
     * At each LANDING of an aborted transfer (its swallowed completion, or a
     * prune finding DRV_SPI freed it with no event) refuseThroughSeq becomes
     * submitSeq + 1 and refuseArmed is set: every request numbered up to that
     * was, or may have been, filled before the landing and is refused when it
     * starts. Written by the SPI completion ISR and read by the task (aligned
     * 32-bit and bool accesses, atomic on PIC32MZ); the task's reads that must
     * agree run under OSAL_CRIT_TYPE_HIGH, which masks that ISR.
     *
     * abortDraining/abortDrainStart: the driver is holding still while a
     * transfer that was running at its abort finishes (DRV_SDSPI_ABORT_DRAIN_MS).
     * abortSuspect: the drain timed out and the transfer is still pending; one
     * LOG_E per such episode. The counters are since boot, reported by SYST:DIAG:SPIB:STAT?. */
    volatile uint32_t                               submitSeq;
    volatile uint32_t                               refuseThroughSeq;
    volatile bool                                   refuseArmed;
    volatile uint32_t                               abortLandings;

    /* #1657: detect-poll diagnostics (DRV_SDSPI_GetDetectStats). Written by the
     * SD task only; the two rings and their sequence numbers are updated and
     * read inside a critical section so a reader never pairs a kind with
     * another entry's R1. */
    uint32_t                                        detPolls;
    uint32_t                                        detFails;
    uint32_t                                        detFailR1;
    uint32_t                                        detFailNoReply;
    uint32_t                                        detFailCmd;
    uint32_t                                        detFailCid;
    uint32_t                                        detFailReleased;
    uint32_t                                        detPollsAfterOther;
    uint32_t                                        detFailsAfterOther;
    uint32_t                                        detPollsLastBit0;
    uint32_t                                        detFailsLastBit0;
    uint32_t                                        detPollsUncaptured;
    uint32_t                                        detRingSeq;
    uint8_t                                         detRingKind[DRV_SDSPI_DETECT_RING_LEN];
    uint8_t                                         detRingR1[DRV_SDSPI_DETECT_RING_LEN];
    uint32_t                                        wrR1Seq;
    uint8_t                                         wrR1Ring[DRV_SDSPI_DETECT_RING_LEN];
    /* #1657: R1 of the command behind the last ABORT_R1, for the re-send log. */
    uint8_t                                         ioAbortR1;
    /* #1657: how the current command ended, for the detect-poll kinds. All
       three are cleared on entry to DRV_SDSPI_CMD_FRAME_PACKET, before its
       early exits; cmdNoReply: it ran out of NCR tries (every R1 byte was
       0xFF); cmdR1Read: its R1 arrived; cmdResyncFail: a resync of a write in
       doubt, run in its place, failed. Diagnostics only. */
    bool                                            cmdNoReply;
    bool                                            cmdR1Read;
    bool                                            cmdResyncFail;
    /* #1657: an SD transfer was accepted for submission since the detect poll
       armed its handover record (set by DRV_SDSPI_SPIWrite/SPIRead/
       SPIWriteRead, cleared where the poll arms). A poll whose every submit
       was refused never started a transfer, so whatever record DRV_SPI holds
       belongs to something else (the CS-release clock, which is submitted
       directly) and the poll counts as uncaptured. */
    bool                                            detXferAccepted;
    uint64_t                                        abortDrainStart;
    bool                                            abortDraining;
    bool                                            abortSuspect;
    uint32_t                                        abortDrains;
    uint32_t                                        abortDrainTimeouts;
    uint32_t                                        abortDequeued;
    uint32_t                                        abortRefused;

} DRV_SDSPI_OBJ;

#endif //#ifndef DRV_SDSPI_LOCAL_H
