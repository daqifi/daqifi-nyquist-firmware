/* #1217: the REAL SD driver, as one host translation unit, for
 * test_1217_abandoned_write.c. Built with warnings off: this is vendored code
 * compiled for a platform it was not written for, and warnings in it are not
 * this test's subject. The driver has one-shot Initialize state and no
 * teardown, so this also gives the test a way to start each case clean. */
/* #1337: lands a stuck transfer at either side of the request numbering in
 * DRV_SDSPI_SetupXfer (test_1217_abandoned_write.c). Empty on target. */
#define SDSPI_1217_CRIT_HOOK 1   /* #1424 audit r2: see stubs/sdspi_1217/osal/osal.h */
void test1337_SeqHook(int point);
#define DRV_SDSPI_TEST_HOOK_SEQ(point) test1337_SeqHook(point)
/* #1337: counts submits refused because an aborted transfer is pending, by site
 * (0 = a buffer submit, 1 = the MISO-release byte). */
void test1337_RefusedHook(int site);
#define DRV_SDSPI_TEST_HOOK_REFUSED(site) test1337_RefusedHook(site)
#include "drv_sdspi.c"
#include "drv_sdspi_driver_interface.c"

/* #1337: a command frame is built and waiting to be sent while an aborted
 * transfer is still pending (read-only: no prune). */
/* #1424 audit r2: the counting check, as the driver task and the submit gate
 * call it. */
bool test1424_AbortedXferPending(void)
{
    return DRV_SDSPI_AbortedXferPending(&gDrvSDSPIObj[0]);
}

bool test1337_FrameBuiltWhilePending(void)
{
    return (gDrvSDSPIObj[0].cmdState == DRV_SDSPI_CMD_SEND_PACKET) &&
            DRV_SDSPI_AbortedXferIsPending(0);
}

unsigned test1337_DrainMs(void)
{
    return (unsigned)DRV_SDSPI_ABORT_DRAIN_MS;
}

/* #1706: the bus-completion timer is armed (a wait is being timed). */
bool test1706_XferTimerArmed(void)
{
    return gDrvSDSPIObj[0].spiXferTimerFlag;
}

void test1217_DriverReset(void)
{
    (void) memset(gDrvSDSPIObj, 0, sizeof(gDrvSDSPIObj));
    for (unsigned i = 0U; i < DRV_SDSPI_INSTANCES_NUMBER; i++)
    {
        /* These are file-scope, so they outlive the memset. Same value as
         * Initialize leaves them, but a previous case may have sent a token
         * through the buffers. */
        (void) memset(gDrvSDSPICmdResponseBuffer[i], 0, sizeof(gDrvSDSPICmdResponseBuffer[i]));
    }
    /* #1706: its log cap is per boot, and each case is a boot. */
    gDrvSDSPIDataTimeoutLogs = 0U;
    /* #1819: the erase-reset log cap is per boot too. Guarded so this file
     * still builds against a driver without #1819 (README: the pair builds
     * against the unfixed driver). */
#ifdef DRV_SDSPI_R1_ERASE_RESET
    gDrvSDSPIEraseResets = 0U;
#endif
}

bool test1217_InResync(void)
{
    const DRV_SDSPI_CMD_STATES st = gDrvSDSPIObj[0].cmdState;
    return (st == DRV_SDSPI_CMD_RESYNC_START) || (st == DRV_SDSPI_CMD_RESYNC_FLUSH) ||
            (st == DRV_SDSPI_CMD_RESYNC_BUSY_CHECK) || (st == DRV_SDSPI_CMD_RESYNC_STOP);
}

/* #1235 r3: the resync is past its flush (the stage is set before the read
 * that follows the flush is submitted, so this holds at submit time). */
bool test1217_ResyncAfterBlock(void)
{
    return test1217_InResync() && (gDrvSDSPIObj[0].resyncStage == DRV_SDSPI_RESYNC_STAGE_AFTER_BLOCK);
}

/* #1235 r4: the resync is before its flush (the 0xFE and the busy reads that
 * precede it). */
bool test1217_ResyncBeforeBlock(void)
{
    return test1217_InResync() && (gDrvSDSPIObj[0].resyncStage == DRV_SDSPI_RESYNC_STAGE_BEFORE_BLOCK);
}

/* #1235 r3: leave a byte in the command-response buffer, as an earlier command
 * would have. Index 9 is written only by the resync's 10-byte flush reads. */
void test1217_PlantResponseByte(unsigned index, uint8_t value)
{
    gDrvSDSPIObj[0].pCmdResp[index] = value;
}

unsigned test1217_WriteRetries(void)
{
    return gDrvSDSPIObj[0].writeInDoubtRetries;
}

unsigned test1217_RetryLimit(void)
{
    return DRV_SDSPI_WRITE_IN_DOUBT_RETRIES;
}

/* #1217 (stale-ring fix): the aborted-transfer ring, read for the tests that
 * pin which handles it may hold. */
unsigned test1217_AbortedRingCount(void)
{
    unsigned n = 0U;
    for (unsigned i = 0U; i < DRV_SDSPI_ABORTED_XFER_SLOTS; i++)
    {
        if (gDrvSDSPIObj[0].abortedXferHandles[i] != DRV_SPI_TRANSFER_HANDLE_INVALID)
        {
            n++;
        }
    }
    return n;
}

DRV_SPI_TRANSFER_HANDLE test1217_LastSubmitted(void)
{
    return gDrvSDSPIObj[0].expectedXferHandle;
}

/* Every ring entry names a transfer DRV_SPI still holds. */
bool test1217_AbortedRingAllPending(void)
{
    for (unsigned i = 0U; i < DRV_SDSPI_ABORTED_XFER_SLOTS; i++)
    {
        const DRV_SPI_TRANSFER_HANDLE h = gDrvSDSPIObj[0].abortedXferHandles[i];
        if ((h != DRV_SPI_TRANSFER_HANDLE_INVALID) &&
                !DRV_SPI_TransferIsPending(gDrvSDSPIObj[0].spiDrvHandle, h))
        {
            return false;
        }
    }
    return true;
}

/* #1255 audit r2: the card model detaches after a dead bus, which closes the
 * window the audit found (a request starting while an abandoned request's
 * transfers are still queued, reached on the board through a failed timer
 * allocation in the resync). This reopens it so the hold decision is tested. */
void test1255_ForceAttached(void)
{
    gDrvSDSPIObj[0].mediaState = SYS_MEDIA_ATTACHED;
}

/* #1337: whether the driver has given up on this transfer (it is in the
 * aborted-transfer ring). The model counts every such transfer DRV_SPI still
 * clocks: one the driver no longer supervises. */
bool test1337_HandleInAbortedRing(DRV_SPI_TRANSFER_HANDLE h)
{
    for (uint8_t slot = 0; slot < DRV_SDSPI_ABORTED_XFER_SLOTS; slot++)
    {
        if ((h != DRV_SPI_TRANSFER_HANDLE_INVALID) && (gDrvSDSPIObj[0].abortedXferHandles[slot] == h))
        {
            return true;
        }
    }
    return false;
}
