/******************************************************************************
  SD Card (SPI) Driver Interface Implementation

  Company:
    Microchip Technology Inc.

  File Name:
    drv_sdspi_driver_interface.c

  Summary:
    SD Card (SPI) Driver Interface implementation

  Description:
    This interface file segregates the SD Card SPI protocol from the underlying
    hardware layer implementation for SPI and Timer System service
*******************************************************************************/

// DOM-IGNORE-BEGIN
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
// DOM-IGNORE-END

// *****************************************************************************
// *****************************************************************************
// Section: Include Files
// *****************************************************************************
// *****************************************************************************

#include <string.h>
#include "driver/spi/drv_spi.h"
#include "drv_sdspi_driver_interface.h"
#include <xc.h>               /* #1255: _CP0_GET_COUNT */
#include "configuration.h"    /* #1255: SYS_TIME_CPU_CLOCK_FREQUENCY */
#include "Util/Logger.h"

// *****************************************************************************
/* Timer Event Handler

  Summary:
    Event handler registered by the SD card driver with the Timer System Service

  Description:
    This event handler is called by the Timer System Service when the requested
    time period has elapsed.

  Remarks:

*/

static void DRV_SDSPI_TimerCallback( uintptr_t context )
{
    bool *flag = (bool *)context;
    *flag = true;
}

// *****************************************************************************
/* SDSPI SPI Driver Event Handler

  Summary:
    Event handler registered by the SD card driver with the SPI Driver

  Description:
    This event handler is called by the SPI Driver when a request is complete

  Remarks:
*/


/* #567 rework (Qodo #590): remember a watchdog-aborted transfer so its late
 * completion -- DRV_SPI has no cancel API -- is ignored exactly once.
 *
 * #1217: record the handle ONLY while DRV_SPI still holds the transfer, i.e.
 * only while a late completion can still arrive. Recording it unconditionally
 * planted an entry whose completion had ALREADY been delivered, so nothing ever
 * consumed it. DRV_SDSPI_ReleaseBus records on every STANDBY trip, almost always
 * after the last transfer finished, and the xfer-timeout path records the very
 * handle whose completion this ring had just swallowed. DRV_SPI hands out the
 * same handle value again after one token-and-index cycle (measured 759.2 s
 * under SD logging), and the stale entry then swallowed that new transfer's
 * real completion. 500 ms later the #567 watchdog aborted it as `xfer-timeout`
 * and recorded it again, so each event re-armed the next. On the bench, 6
 * STANDBY cycles produced 4 abandoned writes in 30 min, each one the swallowed
 * handle, with the SPI queue empty and both DMA channels idle; with no STANDBY
 * cycle first, the same 30 min produced none.
 *
 * The check and the store share one critical section, which masks the DMA
 * completion interrupt (IPL 2, below configMAX_SYSCALL_INTERRUPT_PRIORITY), so
 * the transfer cannot complete between "still pending" and "recorded". */
void DRV_SDSPI_AbortedXferRecord(DRV_SDSPI_OBJ* const dObj)
{
    OSAL_CRITSECT_DATA_TYPE critState;
    uint64_t now;
    bool recorded = false;

    if (dObj->expectedXferHandle == DRV_SPI_TRANSFER_HANDLE_INVALID)
    {
        return;
    }
    /* #1337: a transfer still waiting in DRV_SPI's queue (behind another
     * client's) is taken out of it. It then never reaches the bus, and its
     * buffer is the driver's again now, not whenever the queue reaches it. */
    if (DRV_SPI_TransferCancelQueued(dObj->spiDrvHandle, dObj->expectedXferHandle))
    {
        dObj->abortDequeued++;
        return;
    }
    now = SYS_TIME_Counter64Get();
    critState = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
    if (DRV_SPI_TransferIsPending(dObj->spiDrvHandle, dObj->expectedXferHandle))
    {
        dObj->abortedXferHandles[dObj->abortedXferIdx] = dObj->expectedXferHandle;
        dObj->abortedXferIdx = (uint8_t)((dObj->abortedXferIdx + 1U) % DRV_SDSPI_ABORTED_XFER_SLOTS);
        /* #1235 r5: DRV_SPI still holds it, so its receive buffer can still
         * be written after this. The resync scan stays armed for it. */
        dObj->resyncRxLate = true;
        recorded = true;
    }
    OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, critState);
    /* #1337: it is running. DRV_SDSPI_Tasks holds still until it lands, for up
     * to DRV_SDSPI_ABORT_DRAIN_MS; see lDRV_SDSPI_AbortDrainHolds. */
    if (recorded && !dObj->abortDraining && !dObj->abortSuspect)
    {
        dObj->abortDraining = true;
        dObj->abortDrainStart = now;
        dObj->abortDrains++;
    }
}

/* #1337: an aborted transfer has landed: whatever it was going to write into
 * its receive buffer is there now. Any request numbered up to submitSeq + 1
 * may have had its buffer filled before this (diskio fills alignedBuffer, then
 * the request is numbered in DRV_SDSPI_SetupXfer, so the +1 covers a landing
 * between the two), and is refused when it starts. Runs in the SPI completion
 * ISR, or in the task with that ISR masked. */
/* #1337: called where a submit is refused because an aborted transfer is still
 * pending: site 0 = a buffer submit (the four DRV_SDSPI_SPI* wrappers), site 1 =
 * the MISO-release byte. Empty on target; the host model requires site 0 never
 * to be reached (see DRV_SDSPI_SubmitRefused). */
#ifndef DRV_SDSPI_TEST_HOOK_REFUSED
#define DRV_SDSPI_TEST_HOOK_REFUSED(site)
#endif

static void lDRV_SDSPI_AbortLanded(DRV_SDSPI_OBJ* const dObj)
{
    dObj->refuseThroughSeq = dObj->submitSeq + 1U;
    dObj->refuseArmed = true;
    dObj->abortLandings++;
}

/* #1217: drop every entry whose transfer DRV_SPI no longer holds, BEFORE a new
 * submit. Such an entry can never be consumed (its completion was delivered or
 * will never come), and once DRV_SPI reuses its handle value it would swallow
 * the new transfer's completion. This replaces a forget that ran AFTER the
 * submit (Qodo #590): a short transfer completes from the DMA ISR before
 * DRV_SPI_*TransferAdd returns, so the event handler met the stale entry first
 * and the forget came too late. While an entry's transfer is still pending, its
 * pool slot is in use, so no new transfer can receive that handle value. */
bool DRV_SDSPI_AbortedXferPending(DRV_SDSPI_OBJ* const dObj)
{
    OSAL_CRITSECT_DATA_TYPE critState;
    bool pending = false;

    for (uint8_t slot = 0; slot < DRV_SDSPI_ABORTED_XFER_SLOTS; slot++)
    {
        /* #1424 audit r2: the slot is read INSIDE the critical section. The
         * completion handler records a landing and frees the slot; read
         * outside, a completion between that read and this entry left the
         * freed handle to be asked about, "not pending" came back, and the
         * same landing was counted twice. */
        critState = OSAL_CRIT_Enter(OSAL_CRIT_TYPE_HIGH);
        if (dObj->abortedXferHandles[slot] == DRV_SPI_TRANSFER_HANDLE_INVALID)
        {
            /* empty, or freed by a landing the handler already counted */
        }
        else if (!DRV_SPI_TransferIsPending(dObj->spiDrvHandle, dObj->abortedXferHandles[slot]))
        {
            /* #1337: DRV_SPI let it go without an event to this driver (it
             * frees a transfer whose client handle no longer matches without
             * calling the handler), so it may have delivered: a landing. */
            lDRV_SDSPI_AbortLanded(dObj);
            dObj->abortedXferHandles[slot] = DRV_SPI_TRANSFER_HANDLE_INVALID;
        }
        else
        {
            pending = true;
        }
        OSAL_CRIT_Leave(OSAL_CRIT_TYPE_HIGH, critState);
    }
    return pending;
}

/* #1337: while an aborted transfer is pending, nothing is submitted. A landing
 * needs no check here: every state that fills a buffer and submits it is
 * reached only through a gate that found nothing pending (request start, the
 * drain hold, the retry, the frame build, the detect poll), and nothing becomes
 * pending again before that submit. The one submit that does run while a
 * transfer is pending is the MISO-release byte, refused here; it sends
 * pClkPulseData, which is never a receive buffer, with both chip selects high.
 * Both premises are pinned: the host model fails if a buffer submit is ever
 * reached while a transfer is pending (DRV_SDSPI_TEST_HOOK_REFUSED(0)), and
 * check_1337_cancel_queued.py fails if pClkPulseData is ever anything but sent. */
bool DRV_SDSPI_SubmitRefused(DRV_SDSPI_OBJ* const dObj)
{
    return DRV_SDSPI_AbortedXferPending(dObj);
}

void DRV_SDSPI_SPIDriverEventHandler(
    DRV_SPI_TRANSFER_EVENT event,
    DRV_SPI_TRANSFER_HANDLE transferHandle,
    uintptr_t context
)
{
    DRV_SDSPI_OBJ* dObj = (DRV_SDSPI_OBJ *)context;

    /* #1217: raised first, so a late completion of an aborted transfer (the
     * early return below) cannot leave the card selected for whoever is next on
     * the bus. DRV_SPI raises CS itself only if the client's setup still names
     * the pin, and DRV_SDSPI_SPIWriteWithChipSelectDisabled clears that.
     *
     * Unconditional, and not gated on "no newer SD transfer in progress", because
     * this cannot pull CS from under one: DRV_SPI's queue is FIFO and it asserts
     * the next transfer's CS only after this handler returns (drv_spi.c, the
     * lDRV_SPI_RX_DMA_CallbackHandler tail). A gate would be actively wrong: with
     * a newer SD transfer queued behind a WINC one, it would leave CS low across
     * the WINC transfer. */
    if (!dObj->csHeld)   /* #1255: a held CS is raised at bus release instead */
    {
        SYS_PORT_PinSet(dObj->chipSelectPin);
    }

    /* #567 rework (SD-detect regression fix): the original guard ignored any
     * completion whose handle didn't match expectedXferHandle — but that
     * field is stored only AFTER DRV_SPI_*TransferAdd() returns, and short
     * transfers complete from ISR context before the store executes, so
     * valid completions were dropped (spiTransferStatus stuck IN_PROGRESS,
     * watchdog aborted, the card never initialized — bisected to #567/#578,
     * clean on its parent commit). Accept completions by default; ignore
     * ONLY the late completion of a transfer the watchdog explicitly aborted
     * (recorded at abort time, when the handle is stable), which is the case
     * the #567 guard existed for. */
    for (uint8_t slot = 0; slot < DRV_SDSPI_ABORTED_XFER_SLOTS; slot++)
    {
        if ((dObj->abortedXferHandles[slot] != DRV_SPI_TRANSFER_HANDLE_INVALID) &&
            (transferHandle == dObj->abortedXferHandles[slot]))
        {
            lDRV_SDSPI_AbortLanded(dObj);   /* #1337: before the slot is freed */
            dObj->abortedXferHandles[slot] = DRV_SPI_TRANSFER_HANDLE_INVALID;
            return;
        }
    }

    if (event == DRV_SPI_TRANSFER_EVENT_COMPLETE)
    {
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_COMPLETE;
    }
    else
    {
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
    }
}

// *****************************************************************************
/* SD Card SPI Write

  Summary:
    Writes the requested number of bytes to the SD Card

  Description:
    This API submits a write request to the SPI driver. Reports true if the
    request is accepted successfully by the SPI driver; false otherwise.
  Remarks:
*/

bool DRV_SDSPI_SPIWrite(
    DRV_SDSPI_OBJ* dObj,
    void* pWriteBuffer,
    uint32_t nBytes
)
{
    bool isSuccess = false;
    DRV_SPI_TRANSFER_HANDLE wrTransferHandle;

    /* #1217: prune before the submit, not after. #1337: and submit nothing
     * while an aborted transfer still owns its buffer. */
    if (DRV_SDSPI_SubmitRefused(dObj))
    {
        DRV_SDSPI_TEST_HOOK_REFUSED(0);
        dObj->expectedXferHandle = DRV_SPI_TRANSFER_HANDLE_INVALID;
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
        return false;
    }
    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS;

    DRV_SPI_WriteTransferAdd (dObj->spiDrvHandle, pWriteBuffer, nBytes, &wrTransferHandle);
    dObj->expectedXferHandle = wrTransferHandle;   /* #567: correlate completion */

    if (wrTransferHandle != DRV_SPI_TRANSFER_HANDLE_INVALID)
    {
        isSuccess = true;
        dObj->detXferAccepted = true;   /* #1657: see drv_sdspi_local.h */
    }
    else
    {
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
    }

    return isSuccess;
}

// *****************************************************************************
/* SD Card SPI read

  Summary:
    Reads the requested number of bytes from the SD Card

  Description:
    This API submits a read request to the SPI driver. Reports true if the
    request is accepted successfully by the SPI driver; false otherwise.

  Remarks:
*/

bool DRV_SDSPI_SPIRead(
    DRV_SDSPI_OBJ* dObj,
    void* pReadBuffer,
    uint32_t nBytes
)
{
    bool isSuccess = false;
    DRV_SPI_TRANSFER_HANDLE rdTransferHandle;

    /* #1217: prune before the submit, not after. #1337: and submit nothing
     * while an aborted transfer still owns its buffer. */
    if (DRV_SDSPI_SubmitRefused(dObj))
    {
        DRV_SDSPI_TEST_HOOK_REFUSED(0);
        dObj->expectedXferHandle = DRV_SPI_TRANSFER_HANDLE_INVALID;
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
        return false;
    }
    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS;

    DRV_SPI_ReadTransferAdd (dObj->spiDrvHandle, pReadBuffer, nBytes, &rdTransferHandle);
    dObj->expectedXferHandle = rdTransferHandle;   /* #567: correlate completion */

    if (rdTransferHandle != DRV_SPI_TRANSFER_HANDLE_INVALID)
    {
        isSuccess = true;
        dObj->detXferAccepted = true;   /* #1657: see drv_sdspi_local.h */
    }
    else
    {
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
    }

    return isSuccess;
}

/* #1235 r4: full duplex. SPI clocks MISO whenever it clocks MOSI, and a
 * write-only transfer hands the received bytes to the driver's dummy buffer,
 * discarding them. The resync's 0xFE start token is clocked while a card that
 * has just finished a block may be sending its data-response token, so it is
 * sent with the receive buffer kept: pWriteBuffer and pReadBuffer must not
 * overlap (the transmit byte is still being read while the receive byte
 * arrives). */
bool DRV_SDSPI_SPIWriteRead(
    DRV_SDSPI_OBJ* dObj,
    void* pWriteBuffer,
    void* pReadBuffer,
    uint32_t nBytes
)
{
    bool isSuccess = false;
    DRV_SPI_TRANSFER_HANDLE wrTransferHandle;

    /* #1217: prune before the submit, not after. #1337: and submit nothing
     * while an aborted transfer still owns its buffer. */
    if (DRV_SDSPI_SubmitRefused(dObj))
    {
        DRV_SDSPI_TEST_HOOK_REFUSED(0);
        dObj->expectedXferHandle = DRV_SPI_TRANSFER_HANDLE_INVALID;
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
        return false;
    }
    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS;

    DRV_SPI_WriteReadTransferAdd (dObj->spiDrvHandle, pWriteBuffer, nBytes, pReadBuffer, nBytes, &wrTransferHandle);
    dObj->expectedXferHandle = wrTransferHandle;   /* #567: correlate completion */

    if (wrTransferHandle != DRV_SPI_TRANSFER_HANDLE_INVALID)
    {
        isSuccess = true;
        dObj->detXferAccepted = true;   /* #1657: see drv_sdspi_local.h */
    }
    else
    {
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
    }

    return isSuccess;
}

bool DRV_SDSPI_SPIWriteWithChipSelectDisabled(
    DRV_SDSPI_OBJ* dObj,
    void* pWriteBuffer,
    uint32_t nBytes
)
{
    bool isSuccess = false;
    DRV_SPI_TRANSFER_HANDLE wrTransferHandle;

    /* Disable Chip Select */
    (void) DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, SYS_PORT_PIN_NONE);

    /* #1217: prune before the submit, not after. #1337: and submit nothing
     * while an aborted transfer still owns its buffer. */
    if (DRV_SDSPI_SubmitRefused(dObj))
    {
        DRV_SDSPI_TEST_HOOK_REFUSED(0);
        dObj->expectedXferHandle = DRV_SPI_TRANSFER_HANDLE_INVALID;
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
        return false;
    }
    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS;

    DRV_SPI_WriteTransferAdd (dObj->spiDrvHandle, pWriteBuffer, nBytes, &wrTransferHandle);
    dObj->expectedXferHandle = wrTransferHandle;   /* #567: correlate completion */

    if (wrTransferHandle != DRV_SPI_TRANSFER_HANDLE_INVALID)
    {
        isSuccess = true;
    }
    else
    {
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;

        /* Re-enable Chip Select */
        (void) DRV_SDSPI_SPISpeedSetup(dObj, DRV_SDSPI_SPI_INITIAL_SPEED, dObj->chipSelectPin);
    }

    return isSuccess;
}

// *****************************************************************************
/* SD Card SPI Speed Setup

  Summary:
    Configures the SPI clock frequency.

  Description:
    This function is used by the SD Card driver to switch between the initial
    low frequency and to higher clock frequency once the SD card is initialized.

  Remarks:

*/

bool DRV_SDSPI_SPISpeedSetup(
    DRV_SDSPI_OBJ* const dObj,
    uint32_t clockFrequency,
    SYS_PORT_PIN chipSelectPin
)
{
    bool isSuccess = false;

    DRV_SPI_TRANSFER_SETUP sdspiSetup;

    /* SD Card reads the data on the rising edge of SCK, which means SPI Mode 0
     * and 3 => CPOL = 0, CPHA = 0 and CPOL = 1, CPHA = 1 are supported */

    sdspiSetup.baudRateInHz = clockFrequency;
    sdspiSetup.clockPhase = DRV_SPI_CLOCK_PHASE_VALID_LEADING_EDGE;
    sdspiSetup.clockPolarity = DRV_SPI_CLOCK_POLARITY_IDLE_LOW;
    sdspiSetup.dataBits = DRV_SPI_DATA_BITS_8;
    sdspiSetup.chipSelect = chipSelectPin;
    sdspiSetup.csPolarity = DRV_SPI_CS_POLARITY_ACTIVE_LOW;

    isSuccess = DRV_SPI_TransferSetup(dObj->spiDrvHandle, &sdspiSetup);

    return isSuccess;
}

// *****************************************************************************
/* SD Card SPI driver exclusive access lock

  Summary:
    Locks the SPI driver for exclusive use by the SDSPI driver

  Description:
    SDSPI driver calls this API to lock the SPI driver during the entire command-response
    sequence.

  Remarks:
    None
*/

/* #1255, #1262, #1657: deselect the card and clock one 0xFF with no CS, then
 * wait for it, up to limitTicks of the core timer. Callers have checked that
 * no SD transfer is in progress and none is refused. On expiry the handle
 * goes to the abort ring, so its late completion is ignored, and
 * SdCsTrailTimeouts counts it. */
static void lDRV_SDSPI_ClockDeselected(DRV_SDSPI_OBJ* const dObj, uint32_t limitTicks)
{
    DRV_SPI_TRANSFER_HANDLE h;
    uint32_t t0;

    SYS_PORT_PinSet(dObj->chipSelectPin);
    dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS;
    DRV_SPI_WriteTransferAddNoCs(dObj->spiDrvHandle, dObj->pClkPulseData, 1U, &h);
    dObj->expectedXferHandle = h;
    if (h == DRV_SPI_TRANSFER_HANDLE_INVALID)
    {
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
        return;
    }
    t0 = _CP0_GET_COUNT();
    while ((dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS) &&
           ((_CP0_GET_COUNT() - t0) < limitTicks))
    {
        /* the DMA completion ISR updates spiTransferStatus */
    }
    if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS)
    {
        DRV_SDSPI_AbortedXferRecord(dObj);
        dObj->spiTransferStatus = DRV_SDSPI_SPI_TRANSFER_STATUS_ERROR;
        dObj->csTrailTimeouts++;
        if (dObj->csTrailTimeouts <= 4U)
        {
            LOG_E("SD: deselected clock timed out (n=%lu)", (unsigned long)dObj->csTrailTimeouts);
        }
    }
}

/* #1255, #1262: end an exclusive phase (and any held-CS request in it). Raise
 * SD CS, then clock one 0xFF that does not
 * touch CS: the card releases DataOut only on the clock after CS goes high
 * (SanDisk SD Card Product Manual v2.2, section 5.23.4), and without that clock
 * it can still be driving MISO into the next transfer on the shared bus, which
 * is a WINC transfer. Runs while this driver still holds the exclusive lock, so
 * the byte is queued ahead of any other client's transfer.
 *
 * The byte is a no-CS transfer (DRV_SPI_WriteTransferAddNoCs), not a change to
 * the client setup: DRV_SPI applies a setup when a transfer STARTS, so a byte
 * still queued behind a watchdog-abandoned transfer would start under whatever
 * setup was current by then and assert CS. A no-CS transfer never changes CS,
 * however late it runs; that it runs with CS high relies on no hold being in
 * force then, which is why a request does not take the hold while an earlier
 * one's transfers are still queued (drv_sdspi.c).
 *
 * The wait is for completion bookkeeping: the byte's completion must arrive as
 * this request's, not the next one's. One byte takes well under 1 us at the
 * card clock; the wait is capped at 1 ms, and on expiry the handle goes to the
 * abort ring so its late completion is ignored.
 *
 * Skipped when an SD transfer is still in progress (a lost completion being
 * unwound, e.g. DRV_SDSPI_ReleaseBus): that handle must stay in
 * expectedXferHandle for the abort ring, and the caller raises CS itself. */
static void lDRV_SDSPI_ReleaseHeldCs(DRV_SDSPI_OBJ* const dObj)
{
    dObj->csHeld = false;
    DRV_SPI_ChipSelectHold(dObj->spiDrvHandle, false);
    SYS_PORT_PinSet(dObj->chipSelectPin);
    if (dObj->spiTransferStatus == DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS)
    {
        return;
    }
    if (DRV_SDSPI_SubmitRefused(dObj))   /* #1337 */
    {
        DRV_SDSPI_TEST_HOOK_REFUSED(1);
        return;
    }
    lDRV_SDSPI_ClockDeselected(dObj, (SYS_TIME_CPU_CLOCK_FREQUENCY / 2U) / 1000U);   /* 1 ms */
}

bool DRV_SDSPI_SPIExclusiveAccess(DRV_SDSPI_OBJ* const dObj, bool isExclusive)
{
    bool ok;

    if (isExclusive)
    {
        ok = DRV_SPI_Lock(dObj->spiDrvHandle, true);
        /* #1657: open every exclusive phase with one clock while the card is
         * deselected, so the card's first selected clock of the phase does not
         * follow whatever the bus did since the last SD phase. Same skips as
         * the release byte, for the same reasons (see below). The limit is 5 ms,
         * not 1 ms: the lock does not drain the queue, so the byte can wait
         * behind a WINC transfer that was already in flight. */
        if (ok && (dObj->csLockDepth == 0U) &&
                (dObj->spiTransferStatus != DRV_SDSPI_SPI_TRANSFER_STATUS_IN_PROGRESS) &&
                !DRV_SPI_ClientHasPending(dObj->spiDrvHandle) &&
                !DRV_SDSPI_SubmitRefused(dObj))
        {
            lDRV_SDSPI_ClockDeselected(dObj, (SYS_TIME_CPU_CLOCK_FREQUENCY / 2U) / 200U);   /* 5 ms */
        }
        if (ok && (dObj->csLockDepth < 255U))
        {
            dObj->csLockDepth++;
        }
        return ok;
    }
    bool wasHeld = (dObj->csLockDepth > 0U);
    if (dObj->csLockDepth > 0U)
    {
        dObj->csLockDepth--;
    }
    /* #1262: clock the release byte at the end of EVERY exclusive phase, not
     * only after a held-CS request. A transfer whose CS the SPI driver manages
     * also raises CS with no trailing clock, and the card keeps driving
     * DataOut until it sees one (SanDisk SD Card Product Manual v2.2, section
     * 5.23.4). The next transfer on the shared bus is usually the WiFi
     * module's, and its first byte then reads with bit 7 set: a corrupted
     * command-response state byte, or a HIF header whose group ID reads 0x82
     * for 0x02. The upstream Harmony driver has the same gap
     * (Microchip-MPLAB-Harmony/core#53).
     *
     * wasHeld: only when THIS call drops a lock it holds to depth 0. Some
     * paths release with nothing held (DRV_SDSPI_INIT_ERROR,
     * DRV_SDSPI_ReleaseBus), and the byte must not go out without the bus.
     *
     * Not while this client still has a transfer queued in DRV_SPI (a
     * watchdog-abandoned transfer and whatever queued behind it), the same
     * test the CS hold uses in DRV_SDSPI_Tasks: the byte would queue behind
     * the stuck transfer, time out, and take a slot of the aborted-transfer
     * ring. Overflowing that ring loses the stuck transfer's entry, and its
     * late completion is then taken as the completion of the transfer in
     * progress. Such a phase keeps the behaviour from before this change.
     *
     * csHeld keeps the earlier trigger (#1255) exactly as it was. Only this
     * task submits SD transfers, so none can be added after the check. */
    if ((dObj->csLockDepth == 0U) &&
            (dObj->csHeld ||
             (wasHeld && !DRV_SPI_ClientHasPending(dObj->spiDrvHandle))))
    {
        lDRV_SDSPI_ReleaseHeldCs(dObj);
    }
    return DRV_SPI_Lock(dObj->spiDrvHandle, false);
}

// *****************************************************************************
/* Card Insertion/Removal Polling Timer

  Summary:
    Registers an event handler with the Timer System Service and starts the
    command-response timer.

  Description:
    The registered event handler is called when the time period elapses.

  Remarks:

*/
bool DRV_SDSPI_CardDetectPollingTimerStart(
    DRV_SDSPI_OBJ* const dObj,
    uint32_t period
)
{
    bool isSuccess = false;
    dObj->cardPollingTimerExpired = false;

    dObj->cardPollingTmrHandle = SYS_TIME_CallbackRegisterMS(DRV_SDSPI_TimerCallback,
             (uintptr_t)&dObj->cardPollingTimerExpired, period, SYS_TIME_SINGLE);

    if (dObj->cardPollingTmrHandle != SYS_TIME_HANDLE_INVALID)
    {
        isSuccess = true;
    }

    return isSuccess;
}

// *****************************************************************************
/* Command Response Timer Start

  Summary:
    Registers an event handler with the Timer System Service and starts the
    command-response timer.

  Description:
    The registered event handler is called when the time period elapses.

  Remarks:

*/
bool DRV_SDSPI_CmdResponseTimerStart(
    DRV_SDSPI_OBJ* const dObj,
    uint32_t period
)
{
    bool isSuccess = false;
    dObj->cmdRespTmrExpired = false;

    dObj->cmdRespTmrHandle = SYS_TIME_CallbackRegisterMS(DRV_SDSPI_TimerCallback,
             (uintptr_t)&dObj->cmdRespTmrExpired, period, SYS_TIME_SINGLE);

    if (dObj->cmdRespTmrHandle != SYS_TIME_HANDLE_INVALID)
    {
        isSuccess = true;
    }

    return isSuccess;
}

// *****************************************************************************
/* Command Response Timer Stop

  Summary:
    Stops the command-response timer.

  Description:

  Remarks:

*/

bool DRV_SDSPI_CmdResponseTimerStop( DRV_SDSPI_OBJ* const dObj )
{
    bool isSuccess = false;

    if (dObj->cmdRespTmrHandle != SYS_TIME_HANDLE_INVALID)
    {
        (void) SYS_TIME_TimerDestroy(dObj->cmdRespTmrHandle);
        isSuccess = true;
    }

    return isSuccess;
}

// *****************************************************************************
/* SD Card Timer Start

  Summary:
    Starts the SD card timer.

  Description:
    The registered event handler is called when the time period elapses.

  Remarks:

*/

bool DRV_SDSPI_TimerStart(
    DRV_SDSPI_OBJ* const dObj,
    uint32_t period
)
{
    bool isSuccess = false;
    dObj->timerExpired = false;

    dObj->timerHandle = SYS_TIME_CallbackRegisterMS(DRV_SDSPI_TimerCallback,
             (uintptr_t)&dObj->timerExpired, period, SYS_TIME_SINGLE);

    if (dObj->timerHandle != SYS_TIME_HANDLE_INVALID)
    {
        isSuccess = true;
    }

    return isSuccess;
}

// *****************************************************************************
/* SD Card Timer Stop

  Summary:
    Stops the SD card timer.

  Description:
    The registered event handler is called when the time period elapses.

  Remarks:

*/

bool DRV_SDSPI_TimerStop( DRV_SDSPI_OBJ* const dObj )
{
    bool isSuccess = false;

    if (dObj->timerHandle != SYS_TIME_HANDLE_INVALID)
    {
        (void) SYS_TIME_TimerDestroy(dObj->timerHandle);
        isSuccess = true;
    }

    return isSuccess;
}

/* #567: dedicated start/stop for the SPI bus-completion (DMA) wait timer.
 * Mirrors DRV_SDSPI_TimerStart/Stop but targets spiXferTimer* so it never
 * collides with the shared read/write busy-token timer (timerHandle), which
 * can be concurrently armed while DRV_SDSPI_TASK_SPI_STATUS is waiting.
 * Reuses the generic DRV_SDSPI_TimerCallback (sets *(bool*)context = true). */
bool DRV_SDSPI_SpiXferTimerStart(
    DRV_SDSPI_OBJ* const dObj,
    uint32_t period
)
{
    bool isSuccess = false;
    dObj->spiXferTimerExpired = false;

    dObj->spiXferTimerHandle = SYS_TIME_CallbackRegisterMS(DRV_SDSPI_TimerCallback,
             (uintptr_t)&dObj->spiXferTimerExpired, period, SYS_TIME_SINGLE);

    if (dObj->spiXferTimerHandle != SYS_TIME_HANDLE_INVALID)
    {
        isSuccess = true;
    }

    return isSuccess;
}

bool DRV_SDSPI_SpiXferTimerStop( DRV_SDSPI_OBJ* const dObj )
{
    bool isSuccess = false;

    if (dObj->spiXferTimerHandle != SYS_TIME_HANDLE_INVALID)
    {
        (void) SYS_TIME_TimerDestroy(dObj->spiXferTimerHandle);
        isSuccess = true;
    }

    return isSuccess;
}
