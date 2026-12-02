/*******************************************************************************
  WINC Wireless Driver SPI Communication Support

  File Name:
    wdrv_winc_spi.c

  Summary:
    WINC Wireless Driver SPI Communications Support

  Description:
    Supports SPI communications to the WINC module.
 *******************************************************************************/

//DOM-IGNORE-BEGIN
/*
Copyright (C) 2019-22, Microchip Technology Inc., and its subsidiaries. All rights reserved.

The software and documentation is provided by microchip and its contributors
"as is" and any express, implied or statutory warranties, including, but not
limited to, the implied warranties of merchantability, fitness for a particular
purpose and non-infringement of third party intellectual property rights are
disclaimed to the fullest extent permitted by law. In no event shall microchip
or its contributors be liable for any direct, indirect, incidental, special,
exemplary, or consequential damages (including, but not limited to, procurement
of substitute goods or services; loss of use, data, or profits; or business
interruption) however caused and on any theory of liability, whether in contract,
strict liability, or tort (including negligence or otherwise) arising in any way
out of the use of the software and documentation, even if advised of the
possibility of such damage.

Except as expressly permitted hereunder and subject to the applicable license terms
for any third-party software incorporated in the software and any applicable open
source software license terms, no license or other rights, whether express or
implied, are granted under any patent or other intellectual property rights of
Microchip or any third party.
*/

#include "configuration.h"
#include "definitions.h"
#include "osal/osal.h"
#include "driver/spi/drv_spi.h"
#include "wdrv_winc_common.h"
#include "wdrv_winc_spi.h"
#include "Util/Logger.h"

// *****************************************************************************
// *****************************************************************************
// Section: Data Type Definitions
// *****************************************************************************
// *****************************************************************************

typedef struct
{
    /* This is the SPI configuration. */
    WDRV_WINC_SPI_CFG       cfg;
    DRV_HANDLE              spiHandle;
    DRV_SPI_TRANSFER_HANDLE transferTxHandle;
    DRV_SPI_TRANSFER_HANDLE transferRxHandle;
    OSAL_SEM_HANDLE_TYPE    txSyncSem;
    OSAL_SEM_HANDLE_TYPE    rxSyncSem;
} WDRV_WINC_SPIDCPT;

// *****************************************************************************
// DAQiFi MODIFICATION SENTINEL — if this line causes a build error after an
// MCC/Harmony update, the file was overwritten. Re-apply patches from:
// https://github.com/daqifi/daqifi-nyquist-firmware/wiki/Harmony-Driver-Patches
// Changes: static alignedBuffer[] → CoherentPool pointer, added SetBuffer/IdleForSwap + per-direction busy flags (#1279)
#define DAQIFI_WINC_SPI_PATCHED 1
// *****************************************************************************
// *****************************************************************************
// Section: Global Data
// *****************************************************************************
// *****************************************************************************

static WDRV_WINC_SPIDCPT spiDcpt;
// WiFi SPI DMA staging buffer — allocated from CoherentPool at boot,
// auto-balanced at stream start. Pool-managed instead of static to
// share coherent memory with SD/USB DMA buffers.
static uint8_t* alignedBuffer = NULL;
static uint32_t alignedBufferSize = 0;
/* #1279 (DAQiFi): true from before the FIRST read of alignedBuffer in
 * SPISend/SPIReceive until after the LAST use of it (the post-DMA memcpy).
 * The transfer handles cannot stand in for this: they are INVALID while
 * SPISend's memcpy into alignedBuffer runs and across the TransferAdd retry
 * delay. One flag per direction, so neither relies on nmspi.c's s_spiLock
 * serialising Send and Receive. Plain aligned stores (atomic on PIC32MZ),
 * written only by the transferring task; read by WDRV_WINC_SPI_IdleForSwap
 * with the scheduler suspended. */
static volatile bool gWincSpiTxBusy = false;
static volatile bool gWincSpiRxBusy = false;
/* alignedBuffer is not volatile: without this the compiler may hoist a load
 * of it above busy=true or sink a use below busy=false. Single core, so a
 * compiler barrier is sufficient. */
#define WINC_SPI_BUSY_BARRIER() __asm__ __volatile__("" ::: "memory")
// Capped fail-path logging for the buffer guards — a rejected transfer here
// cascades into M2M_ERR_BUS_FAIL wedges that used to be completely silent
// (#WINC-recovery). The add-fail lines are rate-limited instead (#1234).
static uint8_t gWincSpiFailLogs = 0;

// DRV_SPI_*TransferAdd rejects transfers while the SD card client holds the
// shared bus in exclusive mode (attach-detect polling locks it for several
// task iterations). Retry briefly instead of failing the whole HIF operation
// — task context only, so a tick sleep is safe.
#define WINC_SPI_ADD_RETRIES        100U
static bool WincSpiAddRetryDelay(uint32_t attempt)
{
    if (attempt >= WINC_SPI_ADD_RETRIES) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(1));
    return true;
}

/* #1234: give-up statistics, read by SYSTem:DIAGnostic:SPIBus:STATs?.
 * Updated only off the first-try path: after a retried add, or after the
 * budget ran out. Every update is a short critical section, so the counters
 * stay right even if two tasks ever reached SPISend/SPIReceive at once (today
 * nmspi.c's s_spiLock serialises them), and a reader's snapshot never tears.
 * gWincAddExhSeq counts every give-up; it also picks the ring slot. Not
 * volatile: every access is inside a critical section. */
static uint32_t gWincAddExhTx = 0;
static uint32_t gWincAddExhRx = 0;
static uint32_t gWincAddExhLastMs = 0;
static uint32_t gWincAddRetryMax = 0;
static uint32_t gWincAddExhSeq = 0;
static uint32_t gWincAddExhRing[WDRV_WINC_SPI_EXH_RING_LEN];

/* #1234: the add-fail log line is rate-limited rather than capped per boot,
 * so a stall late in a run still leaves a line. Logging state is touched only
 * by the transferring task; a race between two would at worst add or drop one
 * line, never corrupt the counters above. */
#define WINC_SPI_ADD_FAIL_LOG_MS    1000U
static bool       gWincAddFailLogged = false;
static TickType_t gWincAddFailLogTick = 0;
static uint32_t   gWincAddFailSkipped = 0;

static void WincSpiNoteRetried(uint32_t retries)
{
    taskENTER_CRITICAL();
    if (retries > gWincAddRetryMax) {
        gWincAddRetryMax = retries;
    }
    taskEXIT_CRITICAL();
}

static void WincSpiNoteGiveUp(bool isTx, size_t sz)
{
    const TickType_t now = xTaskGetTickCount();
    const uint32_t nowMs = (uint32_t)now * portTICK_PERIOD_MS;
    uint32_t total;

    taskENTER_CRITICAL();
    if (isTx) {
        gWincAddExhTx++;
    } else {
        gWincAddExhRx++;
    }
    gWincAddExhRing[gWincAddExhSeq % WDRV_WINC_SPI_EXH_RING_LEN] = nowMs;
    gWincAddExhSeq++;
    gWincAddExhLastMs = nowMs;
    total = gWincAddExhSeq;
    taskEXIT_CRITICAL();

    if (gWincAddFailLogged &&
            ((now - gWincAddFailLogTick) < pdMS_TO_TICKS(WINC_SPI_ADD_FAIL_LOG_MS))) {
        gWincAddFailSkipped++;
        return;
    }
    /* log_budget: max=2 */
    LOG_E("WSPI %s add fail: drvHandle=%08lx sz=%u n=%lu +%lu unlogged",
          isTx ? "tx" : "rx", (unsigned long)spiDcpt.spiHandle, (unsigned)sz,
          (unsigned long)total, (unsigned long)gWincAddFailSkipped);
    gWincAddFailLogged = true;
    gWincAddFailLogTick = now;
    gWincAddFailSkipped = 0;
}

void WDRV_WINC_SPI_GetExhaustStats(WDRV_WINC_SPI_EXHAUST_STATS* const out)
{
    uint32_t seq, n, first, i;

    if (out == NULL) {
        return;
    }
    /* A fixed 16-word copy with interrupts masked: well under a microsecond,
     * and only when SPIBus:STATs? is queried, never on the transfer path. */
    taskENTER_CRITICAL();
    out->tx = gWincAddExhTx;
    out->rx = gWincAddExhRx;
    out->lastMs = gWincAddExhLastMs;
    out->retryMax = gWincAddRetryMax;
    seq = gWincAddExhSeq;
    n = (seq < WDRV_WINC_SPI_EXH_RING_LEN) ? seq : WDRV_WINC_SPI_EXH_RING_LEN;
    first = seq - n;                       /* sequence number of the oldest kept */
    for (i = 0; i < n; i++) {
        out->ringMs[i] = gWincAddExhRing[(first + i) % WDRV_WINC_SPI_EXH_RING_LEN];
    }
    out->ringCount = n;
    taskEXIT_CRITICAL();
}

void WDRV_WINC_SPI_ExhaustStatsReset(void)
{
    uint32_t i;

    taskENTER_CRITICAL();
    gWincAddExhTx = 0;
    gWincAddExhRx = 0;
    gWincAddExhLastMs = 0;
    gWincAddRetryMax = 0;
    gWincAddExhSeq = 0;
    for (i = 0; i < WDRV_WINC_SPI_EXH_RING_LEN; i++) {
        gWincAddExhRing[i] = 0;
    }
    gWincAddFailLogged = false;
    gWincAddFailLogTick = 0;
    gWincAddFailSkipped = 0;
    taskEXIT_CRITICAL();
}

void WDRV_WINC_SPI_SetBuffer(uint8_t* buf, uint32_t size) {
    if (buf == NULL || size == 0) return;
    alignedBuffer = buf;
    alignedBufferSize = size;
}

/* #1279: may alignedBuffer be swapped now? Meaningful ONLY with the scheduler
 * suspended (or in a critical section) AND only if WDRV_WINC_SPI_SetBuffer runs
 * before it resumes. Every transfer starts in task context (nmspi.c
 * spi_read/spi_write, the only callers, run under an OSAL mutex), never from
 * an ISR; spiTransferEventHandler only posts semaphores. */
bool WDRV_WINC_SPI_IdleForSwap(void) {
    return !gWincSpiTxBusy && !gWincSpiRxBusy;
}

// *****************************************************************************
// *****************************************************************************
// Section: File scope functions
// *****************************************************************************
// *****************************************************************************

static void spiTransferEventHandler(DRV_SPI_TRANSFER_EVENT event,
        DRV_SPI_TRANSFER_HANDLE handle, uintptr_t context)
{
    switch(event)
    {
        case DRV_SPI_TRANSFER_EVENT_COMPLETE:
            // This means the data was transferred.
            // Post semaphore only — do NOT clear handle here.
            // Handle is cleared in SPISend/SPIReceive AFTER post-DMA
            // memcpy completes. This prevents WaitIdle() from returning
            // true while the task is still using alignedBuffer.
            if (spiDcpt.transferTxHandle == handle)
            {
                OSAL_SEM_PostISR(&spiDcpt.txSyncSem);
            }
            else if (spiDcpt.transferRxHandle == handle)
            {
                OSAL_SEM_PostISR(&spiDcpt.rxSyncSem);
            }

            break;

        case DRV_SPI_TRANSFER_EVENT_ERROR:
            // Post semaphore on error to prevent deadlock in SPISend/SPIReceive.
            if (spiDcpt.transferTxHandle == handle)
            {
                OSAL_SEM_PostISR(&spiDcpt.txSyncSem);
            }
            else if (spiDcpt.transferRxHandle == handle)
            {
                OSAL_SEM_PostISR(&spiDcpt.rxSyncSem);
            }
            break;

        default:
            break;
    }
}

//*******************************************************************************
/*
  Function:
    bool WDRV_WINC_SPISend(void* pTransmitData, size_t txSize)

  Summary:
    Sends data out to the module through the SPI bus.

  Description:
    This function sends data out to the module through the SPI bus.

  Remarks:
    See wdrv_winc_spi.h for usage information.
 */

bool WDRV_WINC_SPISend(void* pTransmitData, size_t txSize)
{
    bool ok = false;
    gWincSpiTxBusy = true;
    WINC_SPI_BUSY_BARRIER();
    if (alignedBuffer == NULL || txSize > alignedBufferSize) {
        if (gWincSpiFailLogs < 8) {
            gWincSpiFailLogs++;
            LOG_E("WSPI tx guard: buf=%p sz=%u cap=%u", alignedBuffer,
                  (unsigned)txSize, (unsigned)alignedBufferSize);
        }
        goto done;
    }
    memcpy(alignedBuffer, pTransmitData, txSize);

    uint32_t attempt = 0;
    do {
        DRV_SPI_WriteTransferAdd(spiDcpt.spiHandle, alignedBuffer, txSize, &spiDcpt.transferTxHandle);
    } while ((DRV_SPI_TRANSFER_HANDLE_INVALID == spiDcpt.transferTxHandle) &&
             WincSpiAddRetryDelay(attempt++));

    if (DRV_SPI_TRANSFER_HANDLE_INVALID == spiDcpt.transferTxHandle)
    {
        WincSpiNoteGiveUp(true, txSize);
        goto done;
    }
    if (attempt > 0U) {
        WincSpiNoteRetried(attempt);
    }

    while (OSAL_RESULT_FALSE == OSAL_SEM_Pend(&spiDcpt.txSyncSem, OSAL_WAIT_FOREVER))
    {
    }

    // DMA complete, buffer no longer in use — mark idle for WaitIdle()
    spiDcpt.transferTxHandle = DRV_SPI_TRANSFER_HANDLE_INVALID;
    ok = true;
done:
    WINC_SPI_BUSY_BARRIER();
    gWincSpiTxBusy = false;
    return ok;
}

//*******************************************************************************
/*
  Function:
    bool WDRV_WINC_SPIReceive(void* pReceiveData, size_t rxSize)

  Summary:
    Receives data from the module through the SPI bus.

  Description:
    This function receives data from the module through the SPI bus.

  Remarks:
    See wdrv_winc_spi.h for usage information.
 */

bool WDRV_WINC_SPIReceive(void* pReceiveData, size_t rxSize)
{
    static uint8_t dummy = 0;
    bool ok = false;
    gWincSpiRxBusy = true;
    WINC_SPI_BUSY_BARRIER();

    if (alignedBuffer == NULL || rxSize > alignedBufferSize) {
        if (gWincSpiFailLogs < 8) {
            gWincSpiFailLogs++;
            LOG_E("WSPI rx guard: buf=%p sz=%u cap=%u", alignedBuffer,
                  (unsigned)rxSize, (unsigned)alignedBufferSize);
        }
        goto done;
    }
    uint32_t attempt = 0;
    do {
        DRV_SPI_WriteReadTransferAdd(spiDcpt.spiHandle, &dummy, 1, alignedBuffer, rxSize, &spiDcpt.transferRxHandle);
    } while ((DRV_SPI_TRANSFER_HANDLE_INVALID == spiDcpt.transferRxHandle) &&
             WincSpiAddRetryDelay(attempt++));

    if (DRV_SPI_TRANSFER_HANDLE_INVALID == spiDcpt.transferRxHandle)
    {
        WincSpiNoteGiveUp(false, rxSize);
        goto done;
    }
    if (attempt > 0U) {
        WincSpiNoteRetried(attempt);
    }

    while (OSAL_RESULT_FALSE == OSAL_SEM_Pend(&spiDcpt.rxSyncSem, OSAL_WAIT_FOREVER))
    {
    }

    memcpy(pReceiveData, alignedBuffer, rxSize);

    // Buffer fully consumed — mark idle for WaitIdle()
    spiDcpt.transferRxHandle = DRV_SPI_TRANSFER_HANDLE_INVALID;
    ok = true;
done:
    WINC_SPI_BUSY_BARRIER();
    gWincSpiRxBusy = false;
    return ok;
}

//*******************************************************************************
/*
  Function:
    bool WDRV_WINC_SPIOpen(void)

  Summary:
    Opens the SPI object for the WiFi driver.

  Description:
    This function opens the SPI object for the WiFi driver.

  Remarks:
    See wdrv_winc_spi.h for usage information.
 */

bool WDRV_WINC_SPIOpen(void)
{
    DRV_SPI_TRANSFER_SETUP spiTransConf = {
        .clockPhase     = DRV_SPI_CLOCK_PHASE_VALID_LEADING_EDGE,
        .clockPolarity  = DRV_SPI_CLOCK_POLARITY_IDLE_LOW,
        .dataBits       = DRV_SPI_DATA_BITS_8,
        .csPolarity     = DRV_SPI_CS_POLARITY_ACTIVE_LOW
    };

    /* #1278: DRV_SPI_TransferSetup stores a 0 rate and reports success, but
     * SPI4_TransferSetup refuses it on every switch to this client, before it
     * writes SPI4BRG or the CKE/CKP bits, and drv_spi.c discards that result.
     * The WINC would then silently run at the previous client's clock and SPI
     * mode. Refuse here instead, before anything is created. */
    if (0U == spiDcpt.cfg.baudRateInHz)
    {
        LOG_E("WiFi SPI: no baudRateInHz in wdrvWincSpiInitData (#1278)\r\n");
        return false;
    }

    if (OSAL_RESULT_TRUE != OSAL_SEM_Create(&spiDcpt.txSyncSem, OSAL_SEM_TYPE_COUNTING, 10, 0))
    {
        WDRV_DBG_ERROR_PRINT("WiFi SPI: txSyncSem create failed\r\n");
        LOG_E("WiFi SPI: txSyncSem create failed (heap exhaustion?)\r\n");
        return false;
    }

    if (OSAL_RESULT_TRUE != OSAL_SEM_Create(&spiDcpt.rxSyncSem, OSAL_SEM_TYPE_COUNTING, 10, 0))
    {
        WDRV_DBG_ERROR_PRINT("WiFi SPI: rxSyncSem create failed\r\n");
        LOG_E("WiFi SPI: rxSyncSem create failed (heap exhaustion?)\r\n");
        return false;
    }

    // Initialize transfer handles to INVALID so WaitIdle() works correctly.
    // Static init leaves them at 0, but INVALID is 0xFFFFFFFF.
    spiDcpt.transferTxHandle = DRV_SPI_TRANSFER_HANDLE_INVALID;
    spiDcpt.transferRxHandle = DRV_SPI_TRANSFER_HANDLE_INVALID;

    if (DRV_HANDLE_INVALID == spiDcpt.spiHandle)
    {
        spiDcpt.spiHandle = DRV_SPI_Open(spiDcpt.cfg.drvIndex, DRV_IO_INTENT_READWRITE | DRV_IO_INTENT_BLOCKING);

        if (DRV_HANDLE_INVALID == spiDcpt.spiHandle)
        {
            WDRV_DBG_ERROR_PRINT("WiFi SPI: DRV_SPI_Open failed (index=%d)\r\n", spiDcpt.cfg.drvIndex);
            LOG_E("WiFi SPI: DRV_SPI_Open(index=%d) failed\r\n", spiDcpt.cfg.drvIndex);
            return false;
        }
        WDRV_DBG_INFORM_PRINT("WiFi SPI: DRV_SPI_Open succeeded (index=%d, handle=%p)\r\n",
                              spiDcpt.cfg.drvIndex, spiDcpt.spiHandle);
    }

    spiTransConf.baudRateInHz = spiDcpt.cfg.baudRateInHz;
    spiTransConf.chipSelect   = spiDcpt.cfg.chipSelect;

    if (false == DRV_SPI_TransferSetup(spiDcpt.spiHandle, &spiTransConf))
    {
        WDRV_DBG_ERROR_PRINT("SPI transfer setup failed\r\n");

        return false;
    }

    DRV_SPI_TransferEventHandlerSet(spiDcpt.spiHandle, spiTransferEventHandler, 0);

    return true;
}

//*******************************************************************************
/*
  Function:
    void WDRV_WINC_SPIInitialize(const WDRV_WINC_SPI_CFG *const pInitData)

  Summary:
    Initializes the SPI object for the WiFi driver.

  Description:
    This function initializes the SPI object for the WiFi driver.

  Remarks:
    See wdrv_winc_spi.h for usage information.
 */

void WDRV_WINC_SPIInitialize(const WDRV_WINC_SPI_CFG *const pInitData)
{
    if (NULL == pInitData)
    {
        return;
    }

    memcpy(&spiDcpt.cfg, pInitData, sizeof(WDRV_WINC_SPI_CFG));

    spiDcpt.spiHandle = DRV_HANDLE_INVALID;
}

//*******************************************************************************
/*
  Function:
    void WDRV_WINC_SPIDeinitialize(void)

  Summary:
    Deinitializes the SPI object for the WiFi driver.

  Description:
    This function deinitializes the SPI object for the WiFi driver.

  Remarks:
    See wdrv_winc_spi.h for usage information.
 */

void WDRV_WINC_SPIDeinitialize(void)
{
    OSAL_SEM_Post(&spiDcpt.txSyncSem);
    OSAL_SEM_Delete(&spiDcpt.txSyncSem);

    OSAL_SEM_Post(&spiDcpt.rxSyncSem);
    OSAL_SEM_Delete(&spiDcpt.rxSyncSem);

    if (DRV_HANDLE_INVALID != spiDcpt.spiHandle)
    {
        DRV_SPI_Close(spiDcpt.spiHandle);
        spiDcpt.spiHandle = DRV_HANDLE_INVALID;
    }
}

//DOM-IGNORE-END
