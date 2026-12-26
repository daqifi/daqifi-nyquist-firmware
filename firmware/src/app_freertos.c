/* LOG_LVL must precede EVERY include: a transitive Logger.h inclusion
 * bakes the LOG_* macros at first sight of the header (Qodo #608). */
#define LOG_LVL LOG_LEVEL_ERROR   /* compile ceiling: ERROR-only — LOG_E compiled in; LOG_D/LOG_I stripped from the binary (boot loop / hot path) */

#include "app_freertos.h"
#include "wdrv_winc_client_api.h"
#include "queue.h"
#include <inttypes.h>
#include <services/UsbCdc/UsbCdc.h>
#include "services/DaqifiPB/DaqifiOutMessage.pb.h"
#include "services/DaqifiPB/NanoPB_Encoder.h"
#include "services/wifi_services/wifi_manager.h"
#include "Util/SpiBusHealth.h"
#include "Util/SdReplyFraming.h"   /* #1399 */
#include "services/sd_card_services/sd_card_manager.h"
#include "HAL/DIO.h"
#include "HAL/UserIC/UserIC.h"
#include "HAL/DioProbe.h"
#include "HAL/UserEdge/UserEdge.h"
#include "HAL/DAC7718/DAC7718.h"
#include "services/SCPI/SCPIDAC.h"
#include "Util/Logger.h"
#include "Util/CoherentPool.h"
#include "Util/StreamingBufferPool.h"
#include "state/data/AInSample.h"
#include "services/UsbCdc/UsbCdc.h"
#include "services/wifi_services/wifi_tcp_server.h"
#include "services/wifi_services/iperf2/iperf2.h"
#include "HAL/NVM/nvm.h"   /* #1153: nvm_MutexInit() */
#include "state/board/NQ3BoardConfig.h"   /* NqBoardConfig_Get(), for every board */

/*
 * SPI Coordination Framework for Future Extensibility
 * 
 * CURRENT STATE - COORDINATION DISABLED:
 * SPI coordination is currently disabled because:
 * - Both WiFi (WINC1500) and SD card use identical SPI Mode 0 (CPOL=0, CPHA=0, 8-bit)
 * - Both operate at standardized 20 MHz frequency (no conflicts)
 * - Harmony SPI driver with 2-client configuration provides adequate coordination
 * - Testing shows electrical compatibility eliminates coordination overhead
 * 
 * TRANSACTION-LEVEL ARBITRATION:
 * Qodo concern: "Removing enable-level mutex without transaction-level arbiter"
 * Response: Harmony SPI driver (drv_spi.c) provides transaction-level arbitration:
 * - Built-in mutexes: mutexClientObjects, mutexTransferObjects, mutexExclusiveUse
 * - Client isolation: Separate handles and transfer queues per client
 * - DMA coordination: Hardware-level arbitration prevents conflicts
 * - Queue management: 64-operation deep queue serializes transactions
 * - Testing validation: 7+ hours stable concurrent operations at 25 MHz
 * 
 * FUTURE USE CASES - WHEN TO ENABLE:
 * Enable SPI coordination when:
 * - Different client frequencies required (speed optimization per client)
 * - Different SPI modes needed (clock polarity/phase differences)
 * - Advanced timing requirements (priority-based preemption)
 * - Enhanced error recovery (per-client fault isolation)
 * - Real-time guarantees needed (deterministic access patterns)
 * 
 * IMPLEMENTATION READY:
 * Complete mutex infrastructure preserved for quick activation when needed.
 */

// Configuration: SPI frequency coordination framework
// 0 = Disabled (current) - both clients use standardized frequency, no runtime overhead
// 1 = Enabled (testing) - client-specific frequencies with mutex coordination
#define SPI0_COORDINATION_ENABLED 0  // Disabled for production - enable for frequency benchmarking

// SPI frequency definitions (reserved for coordination framework)
#include "config/default/configuration.h"
#define SPI0_WIFI_FREQUENCY_HZ      20000000  // Reserved: WiFi target frequency for benchmarking
#define SPI0_SD_FREQUENCY_HZ        20000000  // Reserved: SD target frequency for benchmarking

// Compile-time validation for frequency management
#if (SPI0_COORDINATION_ENABLED == 0)
#define SPI0_STANDARDIZED_FREQUENCY_HZ  20000000  // Both clients must use this when coordination disabled
#if (DRV_SDSPI_SPEED_HZ_IDX0 != SPI0_STANDARDIZED_FREQUENCY_HZ)
#error "SPI frequency mismatch detected! When coordination disabled, standardize frequencies or enable coordination (SPI0_COORDINATION_ENABLED=1)."
#endif
// #1278: the WINC client's rate (wdrvWincSpiInitData.baudRateInHz). Before
// #1278 it had none, so this guard described a WiFi rate nothing applied.
#if (DRV_WINC_SPI_SPEED_HZ_IDX0 != SPI0_STANDARDIZED_FREQUENCY_HZ)
#error "WiFi SPI frequency mismatch! DRV_WINC_SPI_SPEED_HZ_IDX0 must equal the SD rate: different SPI4 rates broke SD writes (#380)."
#endif
#else
// When coordination enabled, validate SD card configuration matches our managed frequency
#if (DRV_SDSPI_SPEED_HZ_IDX0 != SPI0_SD_FREQUENCY_HZ)
#error "SD card frequency mismatch! DRV_SDSPI_SPEED_HZ_IDX0 must match SPI0_SD_FREQUENCY_HZ when coordination enabled."
#endif
#if (DRV_WINC_SPI_SPEED_HZ_IDX0 != SPI0_WIFI_FREQUENCY_HZ)
#error "WiFi SPI frequency mismatch! DRV_WINC_SPI_SPEED_HZ_IDX0 must match SPI0_WIFI_FREQUENCY_HZ when coordination enabled."
#endif
#endif

// SPI0 bus clients for identification and future coordination
typedef enum {
    SPI0_CLIENT_SD_CARD = 0,    // Higher priority
    SPI0_CLIENT_WIFI = 1,       // Lower priority  
    SPI0_CLIENT_MAX
} spi0_client_t;

#if SPI0_COORDINATION_ENABLED
// SPI coordination infrastructure (ENABLED SECTION - compiled when coordination active)
// Timeout values for different operation types
#define SPI0_WIFI_SCPI_TIMEOUT_MS    5     // WiFi SCPI commands (fast response)
#define SPI0_WIFI_DATA_TIMEOUT_MS    20    // WiFi data operations
#define SPI0_SD_TIMEOUT_MS           100   // SD card operations (can wait)
#define SPI0_MUTEX_USE_DEFAULT ((TickType_t)~(TickType_t)0)

// Static variables for SPI coordination
static SemaphoreHandle_t spi0_mutex = NULL;
static spi0_client_t current_owner = SPI0_CLIENT_MAX;
static TaskHandle_t owner_task = NULL;

// Function declarations
bool SPI0_Mutex_Initialize(void);
bool SPI0_Operation_Lock(spi0_client_t client, TickType_t timeout);
void SPI0_Operation_Unlock(spi0_client_t client);
#else
// SPI coordination infrastructure (DISABLED SECTION - current production mode)
// Mutual exclusion approach used instead: SD operations suspended during WiFi streaming
// Placeholder functions compiled as no-ops for minimal overhead
bool SPI0_Mutex_Initialize(void);  // No-op function when coordination disabled
#endif
#include "HAL/ADC.h"
#include "services/streaming.h"
#include "HAL/UI/UI.h"
#include "services/SCPI/SCPIInterface.h"
// *****************************************************************************
// *****************************************************************************
// Section: Global Data Definitions
// *****************************************************************************
// *****************************************************************************


// *****************************************************************************
/* Application Data

  Summary:
    Holds application data

  Description:
    This structure holds the application's data.

  Remarks:
    This structure should be initialized by the APP_Initialize function.
    
    Application strings and buffers are be defined outside this structure.
 */

//! Pointer to board data information 
static tBoardData * gpBoardData;
static tBoardRuntimeConfig * gpBoardRuntimeConfig;
static tBoardConfig * gpBoardConfig;
extern const NanopbFlagsArray fields_discovery;
extern void CrashCapture_Init(void);   /* #552/#1190 crash record: validate, clear only if invalid (exceptions.c) */

// USB transfer constants for SD card callback
// Clamp chunk size to USB buffer capacity with underflow protection
#define USB_TRANSFER_CHUNK_SIZE_RAW     4000U
#define USB_TRANSFER_CHUNK_SIZE \
    ((USBCDC_WBUFFER_SIZE <= 32U) ? 16U : \
     ((USBCDC_WBUFFER_SIZE < USB_TRANSFER_CHUNK_SIZE_RAW) ? \
      (USBCDC_WBUFFER_SIZE - 16U) : \
      USB_TRANSFER_CHUNK_SIZE_RAW))
#define USB_TRANSFER_MAX_RETRIES        10000U   // Maximum retry attempts (10 second timeout at 1ms per retry)

static void app_SystemInit();
static void app_LogResetCause(void);
static void app_USBDeviceTask(void* p_arg);
static void app_WifiTask(void* p_arg);
static void app_SDCardTask(void* p_arg);

void wifi_manager_FormUdpAnnouncePacketCB(const wifi_manager_settings_t *pWifiSettings, uint8_t *pBuffer, uint16_t *pPacketLen) {
    tBoardData * pBoardData = (tBoardData *) BoardData_Get(
            BOARDDATA_ALL_DATA,
            0);
    pBoardData->wifiSettings.ipAddr.Val = pWifiSettings->ipAddr.Val;
    memcpy(pBoardData->wifiSettings.macAddr.addr, pWifiSettings->macAddr.addr, WDRV_WINC_MAC_ADDR_LEN);
    size_t count = Nanopb_Encode(
            pBoardData,
            &fields_discovery,
            pBuffer, *pPacketLen);
    *pPacketLen = count;
}

/* #598: writer shims so READ/LIST data can flow to the requesting
 * interface. Runs on the SD task (pri 5); the TCP write buffer is drained
 * by WifiTask (pri 2) concurrently, so retry-with-delay makes progress. */
static size_t sd_reply_write_usb(const char* data, size_t len)
{
    /* #750: same hazard the TCP path below was fixed for (Qodo #599), and the
     * USB path simply never got it.
     *
     * UsbCdc_WriteToBuffer is all-or-nothing, and the USB circular buffer
     * collapses to STREAMING_USB_MIN (2048 B) after a NON-USB streaming
     * session re-partitions the pool. The reply loop offers up to
     * USB_TRANSFER_CHUNK_SIZE (~4000 B), which can never fit in 2048 — so
     * every write returned 0, the retry loop burned its full 10 s budget per
     * chunk, and SD:GET returned an empty file with SYST:ERR? reading
     * "No error".
     *
     * Measured on the bench: after a 10 s SD-logging session, SD:GET went
     * from 245,464 B (3.7 s) to 0 B, logging
     *     [SD reply] USB timeout: sent 0/16384 bytes after 10000 retries
     * Clamp below the floor; the caller's loop already handles short writes.
     *
     * fw#1361: queued only if the reply has not been abandoned by a new USB
     * opener, checked under the queue's mutex -- the reopen recovery resets
     * the queue under that mutex after marking the abandonment, so a chunk
     * that passed the caller's check cannot land in the new session's queue. */
    if (len > 1024u) {
        len = 1024u;
    }
    return UsbCdc_WriteToBufferUnless(data, len, sd_card_manager_UsbReplyAbandoned);
}

static size_t sd_reply_write_tcp(uint32_t generation, const char* data, size_t len)
{
    /* wifi_tcp_server_WriteBuffer is all-or-nothing (#371 policy), and the
     * TCP circular buffer can be as small as 1400 B after a non-WiFi
     * streaming session re-partitions the pool - a chunk larger than the
     * whole buffer would never fit and the transfer would time out (Qodo
     * #599). Clamp below that floor; the caller loop handles short writes. */
    if (len > 1024u)
    {
        len = 1024u;
    }
    /* #1073: only to the connection that issued the GET/LIST, checked under
     * the write mutex -- see wifi_tcp_server_WriteBufferFor. */
    const size_t n = wifi_tcp_server_WriteBufferFor(generation, data, len);
    /* #1718: drain-on-refusal, as ExecWrite does for a command reply (#1689).
     * A refused write starts no send (WriteBufferChecked returns before its
     * flush), and while a LIST runs, the WifiTask -- the ring's other regular
     * sender -- is parked in sd_card_manager_WaitForCompletionPumped, which
     * pumps USB only. (A GET arms the read and returns, so the WifiTask keeps
     * sending on its own pass; the drain only gets there sooner.) Bytes
     * already in the ring with no send in flight then stay there, during a
     * LIST, for the whole 10 s retry budget: an unsent residue of
     * up to WIFI_WBUFFER_SIZE*3/10 that leaves less room than this chunk, or
     * a send that failed (TcpServerFlush on SOCK_ERR_BUFFER_FULL leaves its
     * bytes queued and tcpInFlight unchanged). So start one here, before the
     * caller's retry delay. TransmitBufferedData() refuses at
     * WIFI_TCP_MAX_IN_FLIGHT -- completions are then owed and chain the next
     * send -- and does nothing on an empty ring. This task already calls it
     * whenever an accepted write crosses the flush threshold, so the send
     * path is not new here; #1399's settle bound already allows for an
     * attempt that flushes. */
    if ((n == 0u) && (len > 0u)) {
        (void) wifi_tcp_server_TransmitBufferedData();
    }
    return n;
}

/* #1399: see app_freertos.h. Aligned words, each stored whole (atomic on the
 * PIC32MZ), so no critical section is needed. The SD task writes the flags of
 * gSdReplyFraming while a listing runs; the reset, from the SCPI task that
 * armed the listing, writes it and gSdReplyFramingPrev while no listing runs
 * (the claim); sd_reply_FramingClose() sets gSdReplyFramingClosed and the
 * reset clears it. */
static volatile uint32_t gSdReplyFraming = 0u;
static volatile uint32_t gSdReplyFramingPrev = 0u;
static volatile uint32_t gSdReplyFramingClosed = 0u;

/* How long the reader waits out a write attempt in flight. A USB attempt is
 * one non-blocking ring write (its mutex is taken with no wait). A TCP attempt
 * can also flush the ring through the WINC driver, whose send path polls and
 * sleeps while the module allocates a buffer (#1399 audit r4), so an attempt
 * can last far longer than one ring copy. The bound covers that; past it the
 * reader does not guess the attempt's outcome (sd_reply_FramingClose). The
 * caller is already a 10 s listing timeout, so a second more costs little. */
#define SD_REPLY_FRAMING_SETTLE_TICKS 1000u

uint32_t sd_reply_FramingReset(void) {
    const uint32_t cur = gSdReplyFraming;
    const uint32_t gen = SdReplyFraming_NextGen(cur);
    /* #1399 audit r5: a closed generation must not outlive its listing -- the
     * counter wraps, and a stale close would abort a later listing that reuses
     * the generation. No listing runs here (the claim), so nothing it closed
     * is still being read for. */
    gSdReplyFramingClosed = 0u;
    /* prev before cur: a reader that sees the new generation in cur and reads
     * prev afterwards finds the word it replaced (Util/SdReplyFraming.h). */
    gSdReplyFramingPrev = cur;
    gSdReplyFraming = gen << SD_REPLY_FRAMING_GEN_SHIFT;
    return gen;
}

uint32_t sd_reply_FramingClose(uint32_t gen) {
    /* #1399 audit r3: close first, so no attempt that starts from here on
     * writes a byte of this listing (Util/SdReplyFraming.h, CLOSED). */
    gSdReplyFramingClosed = SdReplyFraming_ClosedWord(gen);
    /* #1399 audit r1: wait until no write attempt is in flight, so the word
     * covers every byte the transport has accepted. The SD task runs while we
     * sleep: from the USB task (priority 7) a clear BUSY means the SD task is
     * not mid-attempt, as it cannot run while we do; from app_WifiTask
     * (priority 2) the SD task completes an attempt before we run again unless
     * it blocks inside it, and then BUSY is still set. While we sleep, this
     * listing can end and another arm and reset the word (audit r2), so the
     * choice is by generation. If the bound expires with the attempt still in
     * flight, its outcome is unknown, and SdReplyFraming_Unsettled() answers
     * "open" (audit r4): at worst a blank line before the error, never the
     * error glued onto an entry. The close above stops anything after it. */
    uint32_t flags = 0u;
    for (uint32_t i = 0u; i < SD_REPLY_FRAMING_SETTLE_TICKS; i++) {
        const uint32_t cur = gSdReplyFraming;
        const uint32_t prev = gSdReplyFramingPrev;
        if (SdReplyFraming_Settled(cur, prev, gen, &flags)) {
            return flags;
        }
        vTaskDelay(1);
    }
    LOG_E("[SD] LIST timeout: reply attempt still in flight after %u ticks",
          (unsigned)SD_REPLY_FRAMING_SETTLE_TICKS);
    const uint32_t cur = gSdReplyFraming;
    const uint32_t prev = gSdReplyFramingPrev;
    return SdReplyFraming_Unsettled(cur, prev, gen);
}

/* fw#1265: returns the number of bytes the transport accepted (see the
 * declaration). Every `return` below only reports what already happened; no
 * write, retry or abort decision changed. */
size_t sd_card_manager_DataReadyCB(sd_card_manager_mode_t mode, uint8_t *pDataBuff, size_t dataLen) {
    // Defensive checks
    if (pDataBuff == NULL || dataLen == 0) {
        return 0u;
    }

    const sd_card_manager_settings_t* pSet =
            (const sd_card_manager_settings_t*) BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    const bool toTcp = (pSet != NULL) && (pSet->replyTarget == SD_CARD_REPLY_WIFI_TCP);

    /* #599: a TCP-targeted async reply must reach ONLY the connection that
     * issued the GET/LIST.  If that client disconnected (and possibly a
     * different client has since taken the single TCP slot), writing the
     * remaining file bytes + __END_OF_FILE__ into the new client's SCPI
     * stream is an info leak and a parser desync.  Bail when the originating
     * connection no longer owns the slot, and abort the SD READ so it closes
     * the file and resets mode cleanly on its next loop iteration (the LIST
     * path simply finishes with its remaining chunks dropped).
     *
     * #1073: checked before EVERY write of the chunk, not once on entry. The
     * loop below retries while the client's ring is full, which is exactly
     * when a client that stopped reading is reset: checked only on entry, the
     * retries after the close queued the rest of the chunk (up to 6 KB
     * measured) into the successor's fresh ring. The write itself re-checks
     * under the ring's mutex (wifi_tcp_server_WriteBufferFor). */
    const uint32_t replyGeneration = toTcp ? pSet->replyGeneration : 0u;
    const bool isList = (mode == SD_CARD_MANAGER_MODE_LIST_DIRECTORY);   /* #1399 */
    size_t transferredLength = 0;
    uint32_t retryCount = 0;

    while (transferredLength < dataLen) {
        /* fw#1361 item 4: a new USB opener abandoned this reply; send nothing
         * more of it. The short return ends a tagged GET as "transport gone"
         * (no padding, no end line); the untagged and LIST loops stop on the
         * abort, re-requested here as #599 does for a TCP reply (a transfer
         * start clears the first request). */
        if (!toTcp && sd_card_manager_UsbReplyAbandoned()) {
            sd_card_manager_AbortTransfer();
            return transferredLength;
        }
        if (toTcp && !wifi_tcp_server_ConnIsCurrent(replyGeneration)) {
            sd_card_manager_AbortTransfer();
            LOG_E("[SD reply] TCP client changed/gone (gen %u) - reply aborted",
                  (unsigned)replyGeneration);
            return transferredLength;
        }
        size_t remaining = dataLen - transferredLength;
        size_t toSend = (remaining < USB_TRANSFER_CHUNK_SIZE) ? remaining : USB_TRANSFER_CHUNK_SIZE;

        const char *chunk = (const char *) pDataBuff + transferredLength;
        size_t bytesWritten;
        /* #1399: a listing's framing record (Util/SdReplyFraming.h). BUSY from
         * before the write until the store that publishes what it accepted,
         * so a timeout cannot read a word that lags the ring; and a listing
         * whose timeout has closed it writes nothing more, so nothing follows
         * the timeout's snapshot. Listings only: a GET is not framed this way
         * and must not touch a timed-out listing's record. */
        if (isList) {
            gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;
            if (SdReplyFraming_IsClosed(gSdReplyFramingClosed, gSdReplyFraming)) {
                gSdReplyFraming = gSdReplyFraming & ~SD_REPLY_FRAMING_BUSY;
                sd_card_manager_AbortTransfer();
                return transferredLength;
            }
        }
        if (toTcp) {
            bytesWritten = sd_reply_write_tcp(replyGeneration, chunk, toSend);
        } else {
            bytesWritten = sd_reply_write_usb(chunk, toSend);
        }
        if (isList) {
            gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk,
                                                          bytesWritten);
        }

        if (bytesWritten > 0) {
            transferredLength += bytesWritten;
            retryCount = 0;
            // If partial write, yield to let USB drain before retrying
            if (bytesWritten < toSend) {
                vTaskDelay(1);
            }
        } else {
            retryCount++;
            if (retryCount >= USB_TRANSFER_MAX_RETRIES) {
                LOG_E("[SD reply] %s timeout: sent %u/%u bytes after %u retries",
                      toTcp ? "TCP" : "USB",
                      (unsigned)transferredLength, (unsigned)dataLen, (unsigned)retryCount);
                /* #750: give up on the whole transfer, not just this chunk.
                 *
                 * Dropping only the chunk left the read loop to continue and
                 * spend a fresh USB_TRANSFER_MAX_RETRIES (10 s) on every
                 * remaining one — a 47 KB file is ~12 chunks, so the SD
                 * subsystem stayed busy for ~2 minutes and rejected every
                 * SD:GET in the meantime with "SD card busy". It also punched
                 * a fixed-size hole in a file the host was still told had
                 * completed.
                 *
                 * The peer is not reading; the next chunk will not fare
                 * better. Requesting the abort makes the read loop terminate
                 * on its next iteration, which closes the file and resets
                 * mode/state to IDLE through the existing path — the same
                 * mechanism the TCP-client-gone case above already uses.
                 *
                 * Applies to BOTH transports. An earlier revision gated this
                 * on !toTcp, reasoning that the TCP branch already had its own
                 * abort — it does not cover this case. That guard fires only
                 * when wifi_tcp_server_ConnIsCurrent() goes false, i.e. the
                 * client is GONE. A client that is still connected but has
                 * stopped draining keeps clientSocket >= 0 and the same
                 * generation, so the entry guard never fires and the TCP path
                 * kept the exact stall this fix removes for USB (audit of
                 * #753). The two failure modes are client-gone and
                 * client-stalled; each transport needs both. */
                sd_card_manager_AbortTransfer();
                break;
            }
            vTaskDelay(1);
        }
    }

    if (transferredLength < dataLen) {
        LOG_E("[USB] Incomplete transfer: sent %u/%u bytes",
              (unsigned)transferredLength, (unsigned)dataLen);
    }
    return transferredLength;
}

static void app_USBDeviceTask(void* p_arg) {
    // Enable FPU context saving - USB task processes streaming data with voltage conversion
    portTASK_USES_FLOATING_POINT();
    UsbCdc_Initialize();

    // Boost priority after initialization complete
    vTaskPrioritySet(NULL, 7);

    while (1) {
        UsbCdc_ProcessState();
        vTaskDelay(1);
    }
}

static void app_WifiTask(void* p_arg) {
    // Enable FPU context saving - WiFi task processes streaming data with voltage conversion
    portTASK_USES_FLOATING_POINT();
    enum{
        APP_WIFI_STATE_WAIT_POWER_UP=0,
        APP_WIFI_STATE_PROCESS=1,
    };
    const tPowerData *pPowerState=BoardData_Get(BOARDDATA_POWER_DATA,0);
    uint8_t state = APP_WIFI_STATE_WAIT_POWER_UP;
    while (1) {     
        switch (state) {
            case APP_WIFI_STATE_WAIT_POWER_UP:
            {
                if (NULL != pPowerState &&
                        pPowerState->powerState != POWERED_UP &&
                        pPowerState->powerState != POWERED_UP_EXT_DOWN) {
                    state = APP_WIFI_STATE_WAIT_POWER_UP;
                } else {
                    wifi_manager_Init(&gpBoardData->wifiSettings);
                    state = APP_WIFI_STATE_PROCESS;
                }
            }
                break;
            case APP_WIFI_STATE_PROCESS:
            {
                wifi_manager_ProcessState();
                if (NULL != pPowerState &&
                        pPowerState->powerState != POWERED_UP &&
                        pPowerState->powerState != POWERED_UP_EXT_DOWN) {
                    wifi_manager_Deinit();
                    state = APP_WIFI_STATE_WAIT_POWER_UP;
                }
            }
                break;
        }
        vTaskDelay(5 / portTICK_PERIOD_MS);
    }
}

/* DAQiFi SDSPI extensions. Declared here rather than in drv_sdspi.h because
 * that header is vendor-generated; keeping the declaration on the consumer
 * side is how DRV_SDSPI_ReleaseBus has been wired since #WINC-recovery. One
 * declaration for the file, so the two consumers below cannot drift apart. */
extern void DRV_SDSPI_ReleaseBus(SYS_MODULE_OBJ object);
extern bool DRV_SDSPI_HoldsBus(SYS_MODULE_OBJ object);
extern void DRV_SDSPI_MediaPowerCycled(SYS_MODULE_OBJ object);  /* #756 */

/**
 * Gracefully shut down SD card operations from within the SD task context.
 * Drives the state machine through DEINIT -> UNMOUNT_DISK to drain buffers,
 * flush filesystem, close files, and unmount the disk.
 *
 * Must be called from the SD task (drives DRV_SDSPI_Tasks/ProcessState/SYS_FS_Tasks).
 *
 * @param timeoutMs Maximum time to wait for idle
 * @param reason    Human-readable reason for logging
 * @return true if SD reached idle within timeout, false if timed out
 */
static bool app_SDCard_GracefulShutdown(uint32_t timeoutMs, const char* reason) {
    // Every exit below stops the app from calling DRV_SDSPI_Tasks (SUSPENDED /
    // WAIT_POWER_UP), so the SDSPI attach-detect FSM must not be left holding
    // the shared SPI0 bus's exclusive lock — a mid-cycle park used to leave the
    // lock held forever, silently rejecting every WINC transfer (WiFi FW
    // version 0.0.0, bogus chip IDs, NACKed WINC flash updates) until reboot.
    if (sd_card_manager_IsIdle()) {
        DRV_SDSPI_ReleaseBus(sysObj.drvSDSPI0);
        return true;
    }

    LOG_I("[SD] Graceful shutdown: %s", reason);

    // Trigger DEINIT -> UNMOUNT_DISK path (same mechanism as SCPI_StopStreaming)
    sd_card_manager_settings_t* pSDSettings =
        BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS);
    pSDSettings->mode = SD_CARD_MANAGER_MODE_NONE;
    sd_card_manager_UpdateSettings(pSDSettings);

    // Drive the state machine ourselves — we ARE the SD task
    uint32_t waited = 0;
    while (!sd_card_manager_IsIdle() && waited < timeoutMs) {
        DRV_SDSPI_Tasks(sysObj.drvSDSPI0);
        sd_card_manager_ProcessState();
        SYS_FS_Tasks();
        vTaskDelay(pdMS_TO_TICKS(10));
        waited += 10;
    }

    if (!sd_card_manager_IsIdle()) {
        LOG_E("[SD] Graceful shutdown timeout after %u ms: %s",
              (unsigned)timeoutMs, reason);
        DRV_SDSPI_ReleaseBus(sysObj.drvSDSPI0);
        return false;
    }

    LOG_I("[SD] Graceful shutdown complete: %s", reason);
    DRV_SDSPI_ReleaseBus(sysObj.drvSDSPI0);
    return true;
}

/* #925: how long the SDSPI client may be observed holding the shared SPI4
 * exclusive lock, with no SD operation armed, before the SD task treats it as
 * leaked and force-unwinds it.
 *
 * NO ARITHMETIC WORST CASE IS GIVEN HERE, DELIBERATELY. Two successive audits
 * corrected one: first ~5 s to ~10 s (the media-init hold issues TWO commands,
 * CMD9 for the CSD and CMD10 for the CID, not one), then ~10 s upward again
 * (each command is more transfers than the response reads alone). Every
 * revision was wrong in the same direction and each invited the next
 * recalculation. The reason it kept being wrong is structural, not arithmetic,
 * and it is the next paragraph: part of that span was NOT BOUNDED AT ALL
 * (until #1706, below), so there was no finite worst case for a number to be. A margin quoted against an
 * unbounded quantity is meaningless however carefully it is computed, and a
 * maintainer who re-derives one from this comment will be misled by whatever
 * figure sits here. So: none does.
 *
 * What IS true and sufficient. The longest continuously-held span is media
 * initialisation (DRV_SDSPI_INIT_INCR_CLK_SPD_STAT acquires,
 * DRV_SDSPI_INIT_PROCESS_CID releases). Its watchdog-covered parts are each
 * capped at DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS (500 ms) with at most
 * DRV_SDSPI_COMMAND_RESPONSE_TRIES (10) retries per command, so they are
 * finite; its payload reads were not covered at all until #1706 (below). 15 s is set above what the
 * covered parts can take on a card that is responding, and firing on the
 * uncovered parts is the intended behaviour, not an error -- see below. If you
 * are considering LOWERING it, measure, do not calculate.
 *
 * The UNBOUNDED waits are the important part. An earlier revision said
 * "every legitimate hold is bounded by the #567 transfer watchdog". That is
 * FALSE, and an adversarial audit of this PR caught it: three wait states hold
 * the lock while polling spiTransferStatus with NO timer armed and a bare
 * "nothing to do" else-branch -- DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT
 * on the once-per-second post-attach re-verify path, and the CSD and CID data
 * waits inside media init. A lost completion there hangs forever. That is
 * pre-existing (the driver is byte-identical to v3.7.2 here) and is a member
 * of the very failure family #567 and #WINC-recovery were written for.
 *
 * So no threshold can be "above every legitimate hold" -- some have no bound
 * at all. What this one is above is every BOUNDED hold. Firing on one of the
 * unbounded ones is not a false positive: the alternative is a bus held until
 * power-cycle, and the cost of acting is a card remount (DRV_SDSPI_ReleaseBus
 * resets the detect FSM -- see DRV_SDSPI_HoldsBus), which is self-healing.
 * Arming those three states with the #567 watchdog would be the better fix and
 * belongs to that issue, not this one: it changes vendor-driver timing and
 * needs its own bench validation.
 *
 * #1706 has since armed those three states with that watchdog, and two more
 * media-init waits of the same shape (the clock-ramp write and the
 * speed-change read; lDRV_SDSPI_DataWaitStatus in drv_sdspi.c). A lost
 * completion there now ends in the state's error path within
 * DRV_SDSPI_SPI_XFER_TIMEOUT_IN_MS. This threshold is unchanged: it remains
 * the backstop for any hold nothing else ends, and it still errs long.
 *
 * Erring long is nearly free either way: a leaked lock is held forever, so the
 * threshold sets recovery LATENCY, whereas erring short would abort real
 * work. */
#define SD_BUS_LEAK_DWELL_MS  (15000U)

/* #925: how often the watchdog SAMPLES the lock state. The SD task spins at
 * SD_CARD_MANAGER_TASK_DELAY_MS (1 ms), and reading the lock takes a short
 * critical section, which briefly masks the streaming timer ISR. Sampling at
 * 1 kHz would spend SD_BUS_LEAK_DWELL_MS / 1 ms of those per dwell to answer a
 * question 10 Hz answers identically -- the thing being sampled is a condition
 * that must persist for SD_BUS_LEAK_DWELL_MS to mean anything.
 *
 * Written symbolically on purpose: the literals that used to be here (10,000
 * samples, "ten seconds") were correct for the original 10 s dwell and were
 * orphaned the moment it moved to 15 s, one #define above. An audit caught
 * that; deriving them keeps the next change from doing it again. */
#define SD_BUS_LEAK_POLL_MS   (100U)

/* #925: force-unwinds performed by the leak watchdog below, since boot.
 *
 * Deliberately not a file-scope initialiser alone: per #409, .bss is not
 * zeroed by crt0 on an MCLR/IPE-flash reset, so this is also assigned in
 * app_SDCardTask's prologue -- the one task that writes it -- before the loop
 * that can increment it. Read by SYSTem:DIAGnostic:SPIBus:STATs? on an SCPI
 * task; a 32-bit aligned load/store is atomic on PIC32MZ, and the increment is
 * a read-modify-write with exactly one writer (this task), so no critical
 * section is needed -- volatile only stops the compiler caching it across the
 * two contexts. */
static volatile uint32_t gSdBusRecoveries = 0;

uint32_t app_SDCard_BusRecoveryCount(void) {
    return gSdBusRecoveries;
}

/* #930: high-water mark of the observed hold duration, so SD_BUS_LEAK_DWELL_MS
 * can be measured against real holds instead of argued from worst-case
 * arithmetic. Same #409 .bss-not-zeroed reasoning and reset site as
 * gSdBusRecoveries above, same single-writer/no-critical-section reasoning
 * (app_SDCardTask is the only writer; a 32-bit aligned load/store is atomic on
 * PIC32MZ, and volatile only stops the compiler caching it across the SCPI
 * read and this task's write). Updated at the same SD_BUS_LEAK_POLL_MS
 * sampling cadence the dwell decision itself uses, so this is exactly as
 * fine-grained as the value it is meant to inform, no finer. */
static volatile uint32_t gSdBusHoldMaxMs = 0;

uint32_t app_SDCard_BusHoldMaxMs(void) {
    return gSdBusHoldMaxMs;
}

/* #930: record elapsedTicks (an already-computed nowTicks - busHoldSince) into
 * gSdBusHoldMaxMs if it is a new high-water mark. Factored out because the
 * leak watchdog below has THREE sample points -- "the hold just ended",
 * "about to unwind (dwell reached)", and "still holding, still under the
 * dwell threshold" -- and all three need the exact same update. */
static void SdBusHoldMax_Sample(TickType_t elapsedTicks) {
    const uint32_t elapsedMs = (uint32_t)elapsedTicks * portTICK_PERIOD_MS;
    if (elapsedMs > gSdBusHoldMaxMs) {
        gSdBusHoldMaxMs = elapsedMs;
    }
}

bool app_SDCard_HoldsSpiBus(void) {
    return DRV_SDSPI_HoldsBus(sysObj.drvSDSPI0);
}

/**
 * #985: is a WiFi STREAMING session -- specifically that, not either of the
 * other two SPI4 owners -- active right now?
 *
 * Split out of app_SDCard_SpiOwnedByWifi() below, which ORs this term with a
 * WiFi firmware update and the jam quarantine. SD_SuspendReasonText()
 * (SCPIStorageSD.c) has to name WHICH owner it is, and it cannot get that
 * from the composite: calling the composite and then separately re-reading
 * its parts IS the #985 defect -- the parts move between the two reads, so
 * the cause named can be one no single instant ever showed. It needs this
 * term on its own, sampled once alongside the other two.
 *
 * Exposed here rather than re-derived in SCPIStorageSD.c so "WiFi is
 * streaming" keeps one definition in the tree: the Interface_All caveat below
 * is exactly the kind of detail a second copy loses.
 */
bool app_SDCard_WifiStreamActive(void) {
    StreamingRuntimeConfig* pStreamConfig =
        BoardRunTimeConfig_Get(BOARDRUNTIME_STREAMING_CONFIGURATION);
    /* Interface_All is USB+SD — WiFi is NOT used in that mode. Only
     * explicit Interface_WiFi puts WiFi on the SPI bus. */
    return pStreamConfig->IsEnabled &&
           pStreamConfig->ActiveInterface == StreamingInterface_WiFi;
}

/**
 * Check if WiFi needs the SPI bus (streaming to WiFi or firmware update).
 */
bool app_SDCard_SpiOwnedByWifi(void) {
    return app_SDCard_WifiStreamActive() ||
           wifi_manager_IsWifiFirmwareUpdateActive() ||
           SpiBusHealth_IsSdQuarantined();  // #589: jammed-bus quarantine
}

/**
 * #1362: true when the power state lets app_SDCardTask run its pump, i.e. the
 * condition on which it leaves APP_SD_STATE_WAIT_POWER_UP (and SUSPENDED) for
 * PROCESS. False means the task is parked, or about to park, and will step no
 * state the manager is left in. The task itself uses this, so the gate in
 * sd_UpdateSettingsImpl and the task cannot disagree on what "powered" means.
 */
bool app_SDCard_PowerAllowsSd(void) {
    const tPowerData *pPowerState = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    return (pPowerState != NULL) &&
           (pPowerState->powerState == POWERED_UP ||
            pPowerState->powerState == POWERED_UP_EXT_DOWN);
}

/**
 * SD Card Task
 *
 * Power-aware state machine modeled after app_WifiTask.
 * Three states:
 *   WAIT_POWER_UP — waits for device to be powered before SD operations
 *   PROCESS       — normal SD operations; monitors power state and WiFi SPI usage
 *   SUSPENDED     — SD gracefully unmounted while WiFi owns the SPI bus
 */
static void app_SDCardTask(void* p_arg) {
    enum {
        APP_SD_STATE_WAIT_POWER_UP = 0,
        APP_SD_STATE_PROCESS = 1,
        APP_SD_STATE_SUSPENDED = 2,
    };

    /* #409: before anything else in the task, so the window in which an SCPI
     * read could see an unzeroed .bss value is as short as task creation. */
    gSdBusRecoveries = 0;
    gSdBusHoldMaxMs = 0;

    sd_card_manager_Init(&gpBoardRuntimeConfig->sdCardConfig);
    const tPowerData* pPowerState = BoardData_Get(BOARDDATA_POWER_DATA, 0);
    uint8_t state = APP_SD_STATE_WAIT_POWER_UP;

    /* #925 leak-watchdog state. Task locals, not file statics: there is exactly
     * one instance of this task, nothing outside it reads them, and a local is
     * immune to the #409 uninitialised-.bss trap by construction. */
    bool busHoldTiming = false;
    TickType_t busHoldSince = 0;
    TickType_t busPolledAt = 0;

    while (1) {
        /* #589: publish the suspension so the SD SCPI callbacks can refuse an
         * operation that could never complete. Derived on every iteration
         * rather than set at each transition: SUSPENDED already has more than
         * one exit (PROCESS and WAIT_POWER_UP), and a flag written
         * per-transition goes stale the moment another is added.
         *
         * The predicate is OR'd in deliberately. `state` alone would leave the
         * flag false for the whole of app_SDCard_GracefulShutdown() -- up to
         * THREE SECONDS of yielding while the bus is being handed to WiFi --
         * during which a command would still pass the guard and arm work that
         * is about to become unserviceable. Publishing as soon as WiFi claims
         * the bus closes that window; the state term then keeps it true until
         * the task actually leaves SUSPENDED. */
        SpiBusHealth_SetSdSuspended(state == APP_SD_STATE_SUSPENDED ||
                                    app_SDCard_SpiOwnedByWifi());

        /* ⛔ #1055 r4 finding 1: THE OWED SESSION SUMMARY IS EMITTED HERE.
         *
         * Streaming_Stop() snapshots the session's counters into a pending
         * record and raises an SD hold, because stop-time SD loss is still
         * being reported while the teardown drains. The unforced emitter
         * declines while that hold is up and the SD manager is not idle --
         * correct, but only half a design: when the teardown outlives
         * SCPI_PerformStreamingStop()'s bounded wait, that call site has
         * already returned and NOTHING else ever asks again, so the summary
         * is owed forever. Measured as a silent no-summary, not a wrong one.
         *
         * Polled here, in the loop whose own progress IS the teardown, rather
         * than hooked onto a transition inside sd_card_manager.c. Three
         * reasons, in order:
         *   - It matches this loop's existing idiom (see the suspension flag
         *     above): derive on every iteration, because a flag written at
         *     one transition goes stale the moment another is added.
         *   - The emitter already owns the whole decision -- it test-and-clears
         *     a pending flag and consults sd_card_manager_IsIdle() itself -- so
         *     a transition hook would be a second place that has to agree with
         *     it. There is no new state here, and no new ordering rule.
         *   - It keeps this fix out of sd_card_manager.c, which #1124 is
         *     actively changing.
         *
         * Cost when nothing is owed: two volatile bool reads and a return.
         * Latency: one iteration of this loop -- 1 ms in PROCESS, which is the
         * state a post-stop teardown runs in.
         *
         * Exactly-once is the emitter's property, not this call site's: the
         * test-and-clear means this poll and the STOP path cannot both print,
         * whichever reaches it first. */
        Streaming_EmitSessionSummary();

        /* #925: the leak watchdog only samples inside APP_SD_STATE_PROCESS, so
         * its dwell must not survive a trip through any other state. Without
         * this, a hold that had been timing for T seconds when WiFi took the
         * bus would resume its OLD start tick on return -- and the first
         * sample after resuming can legitimately observe a lock the detect FSM
         * acquired one iteration earlier, whose dwell would then read as
         * (T + the whole WiFi session) and fire immediately. That force-unwind
         * would abort a legitimate detect and unmount a mounted card.
         *
         * Derived from `state` on every iteration rather than cleared at each
         * exit, for the same reason the suspension flag above is: PROCESS
         * already has more than one exit, and a reset written per-transition
         * goes stale the moment another is added. */
        if (state != APP_SD_STATE_PROCESS) {
            busHoldTiming = false;
        }

        switch (state) {
            case APP_SD_STATE_WAIT_POWER_UP:
            {
                if (app_SDCard_PowerAllowsSd()) {   /* #1362: one definition */
                    /* #756: every way into this state is boot or a power
                     * drop, and every power drop got here through
                     * app_SDCard_GracefulShutdown, which released the bus. The
                     * card has just been re-powered, so tell the driver now,
                     * before it runs again: it re-detects the card at once
                     * rather than one poll to notice the detach plus one more
                     * to re-attach. A no-op at boot. */
                    DRV_SDSPI_MediaPowerCycled(sysObj.drvSDSPI0);
                    state = APP_SD_STATE_PROCESS;
                } else {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                break;
            }

            case APP_SD_STATE_PROCESS:
            {
                // Check power state — shut down SD if device is powering down
                if (pPowerState != NULL &&
                    pPowerState->powerState != POWERED_UP &&
                    pPowerState->powerState != POWERED_UP_EXT_DOWN) {
                    app_SDCard_GracefulShutdown(3000, "power state dropped");
                    state = APP_SD_STATE_WAIT_POWER_UP;
                    break;
                }

                // Check if WiFi needs exclusive SPI bus access
                if (app_SDCard_SpiOwnedByWifi()) {
                    app_SDCard_GracefulShutdown(3000,
                        SpiBusHealth_IsSdQuarantined() ? "SPI bus quarantine (#589)" :
                        wifi_manager_IsWifiFirmwareUpdateActive()
                            ? "WiFi firmware update" : "WiFi streaming");
                    state = APP_SD_STATE_SUSPENDED;
                    break;
                }

                // Normal SD operations
                DRV_SDSPI_Tasks(sysObj.drvSDSPI0);
                sd_card_manager_ProcessState();
                SYS_FS_Tasks();

                /* #925: shared-SPI4 exclusive-lock leak watchdog.
                 *
                 * app_SDCard_GracefulShutdown() unwinds the lock, but its only
                 * callers are the power-drop and WiFi-ownership branches above.
                 * An ordinary SD session that starts and stops with WiFi off
                 * therefore has NO path that unwinds it, and if the SDSPI FSM
                 * parks holding the lock (the ratchet documented at
                 * DRV_SDSPI_CMD_DETECT_CHK_FOR_CARD, where a rejected write
                 * re-enters the state and re-acquires) every later transfer by
                 * the other client on the bus is rejected until a power cycle.
                 * #589 gave the WiFi/power teardown that net; this is its twin.
                 *
                 * Written as a dwell rather than as a session-end edge, and
                 * both terms are load-bearing:
                 *
                 *  - sd_card_manager_IsIdle() -- no SD operation is armed, so
                 *    there is nothing the caller asked for that this could
                 *    abort.
                 *  - the dwell -- this is what separates a leak from a
                 *    legitimate hold, and FSM state cannot: media init holds
                 *    the lock with sdState == TASK_STATE_IDLE for its whole
                 *    span (see DRV_SDSPI_HoldsBus). It separates them by
                 *    OUTLASTING every hold the driver can complete, which is
                 *    not the same as "every legitimate hold is bounded" --
                 *    three of them are not bounded at all. See
                 *    SD_BUS_LEAK_DWELL_MS for which, and for why firing on one
                 *    of those is a rescue rather than a false positive.
                 *
                 * A session-end edge would also be WRONG rather than merely
                 * different: DRV_SDSPI_ReleaseBus resets the detect FSM, which
                 * unmounts a mounted card (again, see DRV_SDSPI_HoldsBus), so
                 * calling it unconditionally at every stop would remount the
                 * card after every healthy logging session.
                 *
                 * The timer is reset, not merely not-advanced, whenever either
                 * term goes false -- a hold that is released and legitimately
                 * re-taken must start its dwell again, or a busy bus would
                 * accumulate its way to a spurious release.
                 *
                 * All of it is behind an SD_BUS_LEAK_POLL_MS sampling gate, so
                 * the ~1 ms task loop does not pay for a lock read it cannot
                 * use. Both deadline comparisons use the unsigned-difference
                 * form, which is correct across the ~49-day TickType_t wrap. */
                const TickType_t nowTicks = xTaskGetTickCount();
                if ((TickType_t)(nowTicks - busPolledAt) >=
                        pdMS_TO_TICKS(SD_BUS_LEAK_POLL_MS)) {
                    busPolledAt = nowTicks;
                    if (!sd_card_manager_IsIdle() ||
                        !app_SDCard_HoldsSpiBus()) {
                        /* #930: the hold just ended (or was never a hold) --
                         * take the final sample before the timer resets, so
                         * the high-water mark reflects the last real dwell
                         * rather than only the poll before it. A no-op when
                         * busHoldTiming was already false (busHoldSince is
                         * stale in that case, which is why this is gated). */
                        if (busHoldTiming) {
                            SdBusHoldMax_Sample((TickType_t)(nowTicks - busHoldSince));
                        }
                        busHoldTiming = false;
                    } else if (!busHoldTiming) {
                        busHoldTiming = true;
                        busHoldSince = nowTicks;
                    } else if ((TickType_t)(nowTicks - busHoldSince) >=
                               pdMS_TO_TICKS(SD_BUS_LEAK_DWELL_MS)) {
                        /* #930: about to unwind (or already past the dwell) --
                         * sample before anything else in this branch. */
                        SdBusHoldMax_Sample((TickType_t)(nowTicks - busHoldSince));
                        /* Hold the manager's #829 claim across the unwind.
                         *
                         * "Idle" was established by a check that ran earlier
                         * in this same iteration, and the SCPI tasks are
                         * HIGHER priority than this one (USB 7, SD 5), so an
                         * operation can be armed between that check and this
                         * call -- and DRV_SDSPI_ReleaseBus would then reset
                         * the detect FSM underneath a request the user just
                         * made. TryClaim is the primitive that actually
                         * serialises against an arm: it is a test-and-set
                         * inside a critical section, and #829 requires every
                         * SCPI handler to take it BEFORE filling operands.
                         *
                         * That now covers EVERY SD arm in the tree.
                         * SYST:STOR:SD:BENCHmark used to be the exception --
                         * #736 gave it its own testInProgress interlock and no
                         * #829 claim, so it was the one command that could arm
                         * inside this window and have its freshly-armed write
                         * reset underneath it. It takes the claim across its
                         * arm now (SCPI_StorageSDBenchmark, same
                         * claim/mode-last/arm/release shape as the #836
                         * streaming arm), so the TryClaim below excludes it
                         * exactly as it excludes CRC/GET/LISt/DELete/FORmat/
                         * SPACe.
                         *
                         * Failing to claim is not a missed leak: the manager
                         * is busy, so the "held with nothing armed" condition
                         * no longer holds and the dwell correctly restarts. */
                        if (sd_card_manager_TryClaim()) {
                            /* Re-establish BOTH conditions now that the claim
                             * is held, rather than acting on the samples taken
                             * earlier in this iteration.
                             *
                             * Not for the reason it looks like. The race of
                             * "a handler arms and releases its claim between
                             * the sample and the TryClaim" is already
                             * prevented by #829's ordering contract: handlers
                             * write `mode` LAST and release the flag after
                             * arming, so `mode != MODE_NONE` keeps
                             * IsBusyLocked() true and TryClaim would have
                             * FAILED. Since BENCHmark joined that contract
                             * there is no arm outside it, so re-reading
                             * IsIdle() buys nothing against an arm at all.
                             *
                             * It is kept for the OTHER condition, which the
                             * claim says nothing about: the lock may have been
                             * released legitimately since the sample, and
                             * DRV_SDSPI_ReleaseBus resets the detect FSM
                             * UNCONDITIONALLY -- its unwind loop simply finds
                             * nothing to unwind -- so calling it on a free bus
                             * costs a gratuitous card remount for no benefit.
                             * HoldsBus is exactly the gate that exists to
                             * prevent that.
                             *
                             * IsIdle() is re-read alongside it rather than
                             * dropped: it costs one predicate, it keeps the
                             * two terms of the dwell tested as a pair, and it
                             * is the term that would have to carry the weight
                             * again if a future SD path armed without taking
                             * the claim -- which is precisely the state this
                             * watchdog was first written against. */
                            if (sd_card_manager_IsIdle() &&
                                app_SDCard_HoldsSpiBus()) {
                                /* Static string: this task has 1024 words of
                                 * stack and a profiled 468-word peak, and a
                                 * format-arg LOG_* runs vsnprintf on it.
                                 * ReleaseBus logs the unwind depth itself,
                                 * which is the number worth having. */
                                LOG_E("[SD] SPI bus held with nothing armed - "
                                      "unwinding leaked exclusive lock (#925)");
                                DRV_SDSPI_ReleaseBus(sysObj.drvSDSPI0);
                                /* ++ is a read-modify-write, which is not
                                 * atomic on PIC32MZ. One writer today, so
                                 * nothing can be lost -- but the project rule
                                 * is unconditional and this path runs at most
                                 * once per leak, so the guard costs nothing to
                                 * keep it true. */
                                taskENTER_CRITICAL();
                                gSdBusRecoveries++;
                                taskEXIT_CRITICAL();
                            }
                            sd_card_manager_ReleaseClaim();
                        }
                        busHoldTiming = false;
                    } else {
                        /* #930: still holding, still under the dwell
                         * threshold -- sample here too, so a legitimate hold
                         * that never reaches SD_BUS_LEAK_DWELL_MS (media init,
                         * ~13 s worst case per the comment above) still gets
                         * measured at the same 100 ms cadence. */
                        SdBusHoldMax_Sample((TickType_t)(nowTicks - busHoldSince));
                    }
                }

                vTaskDelay(SD_CARD_MANAGER_TASK_DELAY_MS / portTICK_PERIOD_MS);
                break;
            }

            case APP_SD_STATE_SUSPENDED:
            {
                // Check if WiFi released the SPI bus
                if (!app_SDCard_SpiOwnedByWifi()) {
                    if (app_SDCard_PowerAllowsSd()) {   /* #1362 */
                        // SD remounts on-demand when a new SCPI command sets the mode
                        // (LIST, GET, LOG+StartStream, etc.). Logging is NOT auto-resumed
                        // because the file was closed and the streaming session may have ended.
                        LOG_I("[SD] WiFi released SPI bus, resuming SD operations");
                        state = APP_SD_STATE_PROCESS;
                    } else {
                        state = APP_SD_STATE_WAIT_POWER_UP;
                    }
                } else {
                    // Also check power while suspended
                    if (pPowerState != NULL &&
                        pPowerState->powerState != POWERED_UP &&
                        pPowerState->powerState != POWERED_UP_EXT_DOWN) {
                        // No need to shutdown again — already unmounted
                        state = APP_SD_STATE_WAIT_POWER_UP;
                    }
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                break;
            }
        }
    }
}

void app_PowerAndUITask(void) {
    StreamingRuntimeConfig * pRunTimeStreamConf = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);

    portTASK_USES_FLOATING_POINT();
    while (1) {
        Button_Tasks();
        LED_Tasks(pRunTimeStreamConf->IsEnabled);
        Power_Tasks();
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
}

/* Put a stored voltage precision into the runtime config. A value above 10
 * cannot come from CONFigure:VOLTage:PRECision, so it is corrupt, and the
 * board's own default is used instead. The runtime defaults are no fallback:
 * they hold 4 on every board, while NQ3 declares 6 and NQ2 declares 7. */
static void ApplySavedVoltagePrecision(uint8_t savedPrec) {
    const tBoardConfig* pConfig = (const tBoardConfig*)NqBoardConfig_Get();
    StreamingRuntimeConfig* pStreamCfg = BoardRunTimeConfig_Get(
            BOARDRUNTIME_STREAMING_CONFIGURATION);
    pStreamCfg->VoltagePrecision =
            (savedPrec <= 10) ? savedPrec : pConfig->DefaultVoltagePrecision;
}

/* #1153: app_SystemInit()'s boot-time "load this record; if that failed,
 * fall back to factory defaults and persist them" sequence, below, for
 * BOTH TopLevelSettings and Wifi -- identical shape, parameterized by
 * which type to fall back to. Routed through daqifi_settings_Update() like
 * every other load-modify-save site in this PR, even though boot runs
 * single-threaded (before app_TasksCreate()) and is therefore never
 * actually contended: the point is to not carve out an exception to the
 * pattern, not to close a race that exists here today. */
static DaqifiSettingsUpdateDecision BootLoadOrFactoryDefaultFn(
        DaqifiSettings* settings, bool loaded, void* context) {
    if (loaded) {
        return DAQIFI_SETTINGS_UPDATE_OK_NO_SAVE;
    }
    DaqifiSettingsType* pType = (DaqifiSettingsType*)context;
    daqifi_settings_LoadFactoryDeafult(*pType, settings);
    if (*pType == DaqifiSettings_TopLevelSettings) {
        /* #910: the save that follows captures the precision from the runtime
         * config, which InitBoardRuntimeConfig has not filled yet. Without
         * this, the capture replaced the board default with whatever that RAM
         * held: 0, a legal value (integer millivolts). */
        ApplySavedVoltagePrecision(
                settings->settings.topLevelSettings.voltagePrecision);
    }
    return DAQIFI_SETTINGS_UPDATE_SAVE;
}

/* #1464: the RCON status flags that this boot logs and then clears. VREGS
 * (bit 8) is a control bit, not a status flag, so it is deliberately not in
 * this mask (PIC32 FRM DS60001118H, Register 7-1). */
#define APP_RCON_STATUS_MASK ((uint32_t)(RCON_RESET_CAUSE_POR | RCON_RESET_CAUSE_BOR | \
        RCON_RESET_CAUSE_IDLE | RCON_RESET_CAUSE_SLEEP | RCON_RESET_CAUSE_WDTO | \
        RCON_RESET_CAUSE_DMTO | RCON_RESET_CAUSE_SWR | RCON_RESET_CAUSE_EXTR | \
        RCON_RESET_CAUSE_CMR | RCON_RESET_CAUSE_BCFGFAIL | RCON_RESET_CAUSE_BCFGERR))

/**
 * #1464: log why this boot happened, once, in SYST:LOG?, then clear the
 * flags so the next boot's value means something.
 *
 * RCON flags are set by hardware and can only be cleared by software, and
 * BOR is also set by a POR (FRM DS60001118H, Register 7-1, notes 2-3). The
 * FRM asks for them to be cleared after reading (sections 7.3.10 and 7.4.3);
 * nothing in this firmware cleared them before, so the first boot after an
 * update can show flags left by several earlier resets.
 *
 * On a bootloader-linked image the USB bootloader clears two flags before it
 * jumps here: SWR (Bootloader_Initialize, bootloader.c) and EXTR (its MCLR
 * entry check, bootloader/firmware/src/app.c). A software or reset-pin reset
 * therefore arrives without its flag, and a field update cannot change that.
 * POR, BOR, WDTO, DMTO, CMR and BCFGFAIL/BCFGERR are not cleared there and
 * reach the application.
 *
 * Level: an ABNORMAL cause is logged with LOG_E, which SYST:LOG? always
 * shows (every module boots at ERROR level, docs/LOGGING.md). Abnormal means
 * WDTO, DMTO, CMR, BCFGFAIL or BCFGERR, or BOR without POR: a POR also sets
 * BOR (FRM DS60001118H Register 7-1 note 3), so BOR on its own is the
 * brown-out. Every other case (a power-up after USB power was removed, a
 * reset-pin or software reset, or no flag at all) is ordinary and is logged
 * with LOG_I. This file's compile ceiling is ERROR (LOG_LVL above), so that
 * LOG_I is compiled out: an ordinary boot logs no reset-cause line. IDLE and
 * SLEEP are wake flags, not reset causes: they are cleared with the rest.
 */
static void app_LogResetCause(void) {
    static const struct {
        uint32_t mask;
        const char *name;
    } causes[] = {
        { RCON_RESET_CAUSE_POR, "POR" },  { RCON_RESET_CAUSE_BOR, "BOR" },
        { RCON_RESET_CAUSE_EXTR, "EXTR" }, { RCON_RESET_CAUSE_SWR, "SWR" },
        { RCON_RESET_CAUSE_WDTO, "WDTO" }, { RCON_RESET_CAUSE_DMTO, "DMTO" },
        { RCON_RESET_CAUSE_CMR, "CMR" },
        { RCON_RESET_CAUSE_BCFGFAIL, "BCFGFAIL" },
        { RCON_RESET_CAUSE_BCFGERR, "BCFGERR" },
    };
    const uint32_t rcon = (uint32_t)RCON_ResetCauseGet() & APP_RCON_STATUS_MASK;
    char names[48];   /* all nine names with separators: 47 bytes + NUL */
    size_t used = 0;

    names[0] = '\0';
    for (size_t i = 0; i < sizeof(causes) / sizeof(causes[0]); i++) {
        if ((rcon & causes[i].mask) != 0U) {
            int n = snprintf(names + used, sizeof(names) - used, "%s%s",
                             (used != 0U) ? " " : "", causes[i].name);
            if (n < 0 || (size_t)n >= sizeof(names) - used) {
                break;   /* cannot happen with the sizes above; stay bounded */
            }
            used += (size_t)n;
        }
    }
    const bool abnormal =
        ((rcon & (RCON_RESET_CAUSE_WDTO | RCON_RESET_CAUSE_DMTO |
                  RCON_RESET_CAUSE_CMR | RCON_RESET_CAUSE_BCFGFAIL |
                  RCON_RESET_CAUSE_BCFGERR)) != 0U) ||
        (((rcon & RCON_RESET_CAUSE_BOR) != 0U) &&
         ((rcon & RCON_RESET_CAUSE_POR) == 0U));
    if (abnormal) {
        /* log_budget: max=47 -- the nine names above, space-separated */
        LOG_E("Reset cause: %s (RCON 0x%08lX)", names, (unsigned long)rcon);
    } else {
        LOG_I("Reset cause: %s (RCON 0x%08lX)",
              (used != 0U) ? names : "none flagged", (unsigned long)rcon);
    }
    /* Clear only the flags just read: a flag set after the read survives
     * for the next boot instead of being lost. */
    if (rcon != 0U) {
        RCON_ResetCauseClear((RCON_RESET_CAUSE)rcon);
    }
}

void app_SystemInit() {
    /* #1464: first, so the line is logged even if a later step hangs. */
    app_LogResetCause();
    // #347 / #350: init the shared SCPI response-buffer mutex before any
    // transport creates its SCPI context or dispatches a callback.
    SCPI_ResponseBuf_Init();
    SCPI_StatusLock_Init();   /* #852: OPER/QUES status-register lock */
    /* #1153: the recursive NVM mutex, before the very first settings
     * load/save sequence a few lines below (and before any transport task
     * is created further down this function). Explicit rather than lazy --
     * see nvm_MutexInit()'s own doc comment for why. */
    nvm_MutexInit();

    // Initialize SPI coordination framework (currently disabled)
    // Note: Coordination disabled (SPI0_COORDINATION_ENABLED=0) - no runtime overhead
    // To enable frequency benchmarking: Set SPI0_COORDINATION_ENABLED=1 and rebuild
    if (!SPI0_Mutex_Initialize()) {
        // No-op when coordination disabled - always returns true
    }
    
    DaqifiSettings tmpTopLevelSettings;
    DaqifiSettings tmpSettings;

    gpBoardData = BoardData_Get(
            BOARDDATA_ALL_DATA,
            0);

    gpBoardConfig = BoardConfig_Get(
            BOARDCONFIG_ALL_CONFIG,
            0);

    gpBoardRuntimeConfig = BoardRunTimeConfig_Get(
            BOARDRUNTIMECONFIG_ALL_CONFIG);



    // Initialize the variable to 0s
    memset(&tmpTopLevelSettings, 0, sizeof (tmpTopLevelSettings));
    memset(&tmpSettings, 0, sizeof (tmpSettings));


    // Try to load TopLevelSettings from NVM - if this fails, store default
    // settings to NVM (first run after a program)
    {
        DaqifiSettingsType topLevelType = DaqifiSettings_TopLevelSettings;
        daqifi_settings_Update(DaqifiSettings_TopLevelSettings,
                &tmpTopLevelSettings, BootLoadOrFactoryDefaultFn,
                &topLevelType);
    }

    /* #909: the bootloader now preserves the settings pages across an in-app
     * update (it erases only the lower flash panel), so a LOADED TopLevel page
     * still carries the PREVIOUS build's revision strings. InitBoardConfig
     * copies those straight into the live board config, and that is what
     * CONF:CAPabilities:JSON?'s identity.firmware_rev reports -- so without
     * this the device would report its old version forever after an update.
     *
     * Before #909 the revision advanced only as a SIDE EFFECT of the
     * whole-flash erase destroying this page, which forced the factory-default
     * branch above; that branch stamps the current revision itself, so on that
     * path this call re-stamps the same values it already holds.
     *
     * IN MEMORY ONLY -- this deliberately does NOT write NVM.
     *
     * An earlier revision of this change persisted the refreshed revision here.
     * That was wrong in the one way this PR must not be wrong:
     * daqifi_settings_SaveToNvm ERASES the TopLevel page before writing the new
     * row, so a failed row write leaves the page BLANK, and the next boot then
     * takes the factory-default branch above and loses the user's voltage
     * precision, calibration selection, friendly name and USB auto-power -- the
     * exact loss #909 exists to prevent, introduced by #909's own fix, on the
     * very boot that follows a firmware update.
     *
     * Nothing needs the write. boardFirmwareRev reaches the outside world only
     * through InitBoardConfig -> boardConfig (BoardConfig.c), which is seeded
     * from this in-memory struct on EVERY boot, so re-stamping here makes
     * CONF:CAPabilities:JSON? report the running build's revision every time.
     * The NVM copy simply lags until the next ordinary TopLevel save, and
     * daqifi_settings_SaveToNvm re-stamps both revision strings itself on any
     * such save, so it self-heals with no code here.
     *
     * Placed before InitBoardConfig so the live config is correct on the FIRST
     * boot after an update rather than one boot later. */
    daqifi_settings_RefreshTopLevelRevisions(
            &tmpTopLevelSettings.settings.topLevelSettings);

    // Load board config structures with the correct board variant values
    InitBoardConfig(&tmpTopLevelSettings.settings.topLevelSettings);
    InitBoardRuntimeConfig(tmpTopLevelSettings.settings.topLevelSettings.boardVariant);

    // #436: build *IDN? model+SN strings here, AFTER InitBoardConfig
    // populated boardSerialNumber from DEVSN1:DEVSN0 and BEFORE any of
    // the transport tasks (USB / WiFi / SCPI) are xTaskCreate'd later in
    // this same function.  Sequential ordering inside app_SystemInit is
    // the synchronization — see SCPI_InitIdentification's docstring for
    // the full rationale, including why "pre-scheduler" is the wrong
    // mental model (we're inside priority-1 APP_FREERTOS_Tasks).
    SCPI_InitIdentification();

    CoherentPool_Init();
    // Allocate WiFi SPI DMA staging buffer from coherent pool at boot
    // (needed before WiFi init; auto-balanced at stream start)
    {
        #define WIFI_DMA_BOOT_SIZE (32U * 1024U)
        uint8_t* wifiBuf = CoherentPool_Alloc("WiFi_SPI", WIFI_DMA_BOOT_SIZE);
        if (wifiBuf != NULL) {
            extern void WDRV_WINC_SPI_SetBuffer(uint8_t* buf, uint32_t size);
            WDRV_WINC_SPI_SetBuffer(wifiBuf, WIFI_DMA_BOOT_SIZE);
        }
    }
    StreamingBufferPool_Init(USBCDC_CIRCULAR_BUFF_SIZE, WIFI_CIRCULAR_BUFF_SIZE,
                             ENCODER_BUFFER_DEFAULT, SD_CARD_MANAGER_DEFAULT_CIRCULAR_SIZE,
                             DEFAULT_AIN_SAMPLE_COUNT);
    InitializeBoardData(gpBoardData);

    // Apply persisted voltage precision to streaming runtime config
    ApplySavedVoltagePrecision(
            tmpTopLevelSettings.settings.topLevelSettings.voltagePrecision);

    // #14: Seed the runtime friendly-name cache from persisted NVM.
    daqifi_settings_SeedFriendlyName(
            tmpTopLevelSettings.settings.topLevelSettings.friendlyDeviceName);

    // Try to load WiFiSettings from NVM - if this fails, store default
    // settings to NVM (first run after a program)
    {
        DaqifiSettingsType wifiType = DaqifiSettings_Wifi;
        daqifi_settings_Update(DaqifiSettings_Wifi, &tmpSettings,
                BootLoadOrFactoryDefaultFn, &wifiType);
    }
    // Move temp variable to global variables.
    // #29: the old force-false of the deprecated FW-update flag is gone — that
    // slot is now powerSaveDisabled and the NVM-loaded value is meaningful
    // (pre-#29 NVM only ever holds false there = power-save enabled).
    memcpy(&gpBoardRuntimeConfig->wifiSettings,
            &tmpSettings.settings.wifi,
            sizeof (wifi_manager_settings_t));
    memcpy(&gpBoardData->wifiSettings,
            &tmpSettings.settings.wifi,
            sizeof (wifi_manager_settings_t));

    // Load factory calibration parameters. #908: a blank/invalid page is NOT
    // re-stamped from the runtime array (still identity, CalM=1/CalB=0) --
    // the next boot would load that as a genuine factory cal and the "never
    // calibrated" signal would be gone for good. Flag and log it instead.
    if (!daqifi_settings_LoadADCCalSettings(
            DaqifiSettings_FactAInCalParams,
            &gpBoardRuntimeConfig->AInChannels)) {
        daqifi_settings_MarkFactoryCalMissing();
        /* #908 Qodo: "readings use identity calibration" overclaimed --
         * the calVals branch immediately below can still load a valid USER
         * calibration over these identity defaults before any reading is
         * taken, so identity is only the FACTORY baseline, not necessarily
         * what streaming ends up using. */
        LOG_E("Factory ADC calibration is missing or invalid; the factory "
              "baseline defaults to identity until CONF:ADC:SAVEFcal is run.");
    }
    /* #1185: say WHY (blank vs populated-but-invalid) in CONF:CAP:JSON?'s
     * identity.cal.factory_slot. Read-only: it touches no coefficients. */
    daqifi_settings_ProbeFactoryCalSlot();
    // If calVals has been set to 1 (user cal params), overwrite with user 
    // calibration parameters
    if (tmpTopLevelSettings.settings.topLevelSettings.calVals) {
        daqifi_settings_LoadADCCalSettings(
                DaqifiSettings_UserAInCalParams,
                &gpBoardRuntimeConfig->AInChannels);
    }
    /* Defensive boot-time zero-init of file-static module state for
     * subsystems whose globals live in retained-RAM regions (kseg0
     * best-fit `.bss.*` outside `_bss_begin..end`, COHERENTBSS in
     * kseg1). crt0 does not zero those; without these calls the
     * statics retain values across MCLR / IPE flash. See #409. */
    wifi_manager_BootInit();
    CrashCapture_Init();   /* #1190: validate the persistent crash record (survives reset); zero it ONLY if invalid */

    // Power initialization - enables 3.3V rail by default - other power
    // functions are in power task
    Power_Init(&gpBoardConfig->PowerConfig,
            &gpBoardData->PowerData,
            &gpBoardRuntimeConfig->PowerWriteVars);

    UI_Init(&gpBoardConfig->UIConfig,
            &gpBoardData->UIReadVars,
            &gpBoardData->PowerData);

    // Init DIO Hardware
    DIO_InitHardware(gpBoardConfig, gpBoardRuntimeConfig);

    // #666: park the input-capture units (disabled, IRQ off, priority 3)
    UserIC_Initialize();

    // Write initial values
    DIO_WriteStateAll();
    DIO_TIMING_TEST_INIT();

    // Init DIO debug probe framework AFTER default DIO state is applied
    // so ad-hoc probes start from a known quiescent pin state.
    DioProbe_Init();
    // #667: park edge-event (INT1-4) + pulse-totalizer (Timer8/9) hardware.
    UserEdge_Initialize();
    /* #716: does the silicon's clock match what this image was built for?
     *
     * FPLLMULT lives in DEVCFG2, a device Configuration Word. Our USB
     * bootloader deliberately refuses to program config words, and erratum 45
     * (DS80000663 Rev R) says run-time self-programming of them is not
     * functional with no workaround — so a field firmware update CANNOT move a
     * device's PLL. PBxDIV, by contrast, is an ordinary register write in
     * SystemInit and does get updated. A unit manufactured at 200 MHz that
     * takes the 252 MHz image therefore runs PBCLK3 at 66.67 MHz while this
     * build expects 84 MHz.
     *
     * The clock-derived paths now read the real rate, so the device streams
     * accurately either way. This check exists because the condition is
     * otherwise invisible: nothing else tells the operator that a unit is
     * running below its intended clock and will never reach the documented
     * ceilings until it is physically reprogrammed. */
    if (!TimerApi_ClockMatchesBuild()) {
        /* #1039 (#1000 class): the old text was 295 fixed bytes plus two %u
         * substitutions (10 each at the 32-bit worst case, "4294967295"), a
         * 315-byte worst case against Logger's 125-byte effective ceiling
         * (LOG_MESSAGE_SIZE 128, minus vsnprintf's 2-byte and the clamp's
         * 3-byte reservation in LogMessageFormatImpl). It therefore lost more
         * than half its text on EVERY firing -- including the remedy, which
         * was the last clause. The text below is 99 fixed bytes, worst case
         * 99+20 = 119, margin 6.
         *
         * What was cut is narrative, not remedy, and it lives in the block
         * comment above: why a firmware update cannot move the PLL (DEVCFG2 +
         * erratum 45), and that the clock-derived rates read the ACTUAL clock
         * so streaming stays accurate while the ceilings sit lower. The
         * emitted line keeps the two clock values, the issue tag, and the one
         * thing the operator can act on -- reprogram the part with a
         * PICkit/IPE, which a firmware update will not do for them. */
        LOG_E("Clock mismatch (#716): PBCLK3 %u Hz, built for %u Hz - "
              "reprogram via PICkit/IPE, not a firmware update.",
              (unsigned)TimerApi_PeripheralClockHz(),
              (unsigned)TIMER_CLOCK_FRQ_BUILT);
    }

    Streaming_Init(&gpBoardConfig->StreamingConfig,
            &gpBoardRuntimeConfig->StreamingConfig);
    Streaming_UpdateState();

    ADC_Init(
            gpBoardConfig,
            gpBoardRuntimeConfig,
            gpBoardData);
    
    // Initialize DAC7718 global structures (NQ3 only)
    if (gpBoardConfig->BoardVariant == 3) {
        DAC7718_InitGlobal();
        SCPIDAC_InitGlobal(); // #990 Finding 0: command-serialization mutex
        LOG_D("DAC7718 global structures initialized - hardware init deferred until power up");
        LOG_D("Board config AOut modules: Size=%d", gpBoardConfig->AOutModules.Size);
    }
    
    EVIC_SourceEnable(INT_SOURCE_CHANGE_NOTICE_A);
}

#if SPI0_COORDINATION_ENABLED
/* 
 * Full SPI Coordination Implementation (Currently Disabled)
 * Ready for activation when client-specific requirements emerge
 */
bool SPI0_Mutex_Initialize(void)
{
    if (spi0_mutex == NULL) {
        spi0_mutex = xSemaphoreCreateMutex();
        if (spi0_mutex == NULL) {
            return false;
        }
        current_owner = SPI0_CLIENT_MAX;
        owner_task = NULL;
    }
    return true;
}

// Client-specific SPI configuration management
bool SPI0_Context_Apply(spi0_client_t client)
{
    // Get client-specific frequency
    uint32_t frequency = (client == SPI0_CLIENT_WIFI) ? 
                        SPI0_WIFI_FREQUENCY_HZ : SPI0_SD_FREQUENCY_HZ;
    
    // Optimization: Skip setup if frequencies are identical (no switching needed)
    if (SPI0_WIFI_FREQUENCY_HZ == SPI0_SD_FREQUENCY_HZ) {
        return true;  // No frequency change needed
    }
    
    // Open temporary handle to SPI0 driver for frequency configuration
    DRV_HANDLE tempHandle = DRV_SPI_Open(DRV_SPI_INDEX_0, DRV_IO_INTENT_READWRITE);
    if (tempHandle == DRV_HANDLE_INVALID) {
        return false;
    }
    
    DRV_SPI_TRANSFER_SETUP setup = {
        .baudRateInHz = frequency,
        .chipSelect = SYS_PORT_PIN_NONE,  // Both clients manage their own CS
        .clockPhase = DRV_SPI_CLOCK_PHASE_VALID_LEADING_EDGE,
        .clockPolarity = DRV_SPI_CLOCK_POLARITY_IDLE_LOW,
        .dataBits = DRV_SPI_DATA_BITS_8
    };
    
    bool result = DRV_SPI_TransferSetup(tempHandle, &setup);
    
    // Close temporary handle
    DRV_SPI_Close(tempHandle);
    
    return result;
}

bool SPI0_Operation_Lock(spi0_client_t client, TickType_t timeout)
{
    if (spi0_mutex == NULL || client >= SPI0_CLIENT_MAX) {
        return false;
    }
    
    TickType_t wait_time = (timeout == SPI0_MUTEX_USE_DEFAULT) ? 
                          pdMS_TO_TICKS(20) : timeout;
    
    if (xSemaphoreTake(spi0_mutex, wait_time) == pdTRUE) {
        // Apply client-specific SPI configuration (frequency optimization)
        SPI0_Context_Apply(client);
        
        current_owner = client;
        owner_task = xTaskGetCurrentTaskHandle();
        return true;
    }
    
    return false;
}

void SPI0_Operation_Unlock(spi0_client_t client)
{
    if (spi0_mutex == NULL || client >= SPI0_CLIENT_MAX) {
        return;
    }
    
    if (current_owner == client && owner_task == xTaskGetCurrentTaskHandle()) {
        current_owner = SPI0_CLIENT_MAX;
        owner_task = NULL;
        xSemaphoreGive(spi0_mutex);
    }
}

#else
/*
 * Minimal SPI Framework (Currently Active)
 * 
 * SPI coordination disabled due to electrical compatibility:
 * - Both clients use SPI Mode 0 (CPOL=0, CPHA=0, 8-bit)
 * - Both use 20 MHz frequency (standardized)
 * - Harmony driver handles multi-client coordination adequately
 * 
 * To enable full coordination: Set SPI0_COORDINATION_ENABLED to 1
 */
bool SPI0_Mutex_Initialize(void)
{
    // Placeholder initialization for future coordination needs
    // Currently no-op due to electrical compatibility of SPI clients
    return true;
}
#endif

static void app_TasksCreate() {
    BaseType_t errStatus;
    // Stack sizes profiled under stress: 16ch@5kHz PB/CSV/JSON + SD file ops + WiFi TCP.
    // Sized at 2-3x measured peak usage. See issue #230 for profiling data.
    // WARNING: If recursive SD directory listing is enabled, SDCardTask needs 10KB+.
    errStatus = xTaskCreate((TaskFunction_t) app_PowerAndUITask,
            "PowerAndUITask",
            640,   // Profiled: 226+64 FPU = 290 words peak. 2x margin = 580, rounded to 640. (was 4096)
            NULL,
            7,
            NULL);
    if (errStatus != pdTRUE) {
        LOG_E("FATAL: Failed to create PowerAndUITask\r\n");
        while (1);
    }

    errStatus = xTaskCreate((TaskFunction_t) app_USBDeviceTask,
            "USBDeviceTask",
            USBDEVICETASK_SIZE,  // 3072 — SCPI callbacks use 256-512 byte local buffers
            NULL,
            2,
            NULL);
    if (errStatus != pdTRUE) {
        LOG_E("FATAL: Failed to create USBDeviceTask\r\n");
        while (1);
    }

    errStatus = xTaskCreate((TaskFunction_t) app_WifiTask,
            "WifiTask",
            1500,  // Post-#353 Option 2: SCPI dispatch via TCP now runs on this
                   // task's stack (microrl + libscpi + handler chain). Pre-change
                   // profile: 360 peak. Sized to match WDRV_WINC_Tasks'
                   // post-#354 budget (1500 words, ~800 SCPI-over-TCP peak).
            NULL,
            2,
            NULL);
    if (errStatus != pdTRUE) {
        LOG_E("FATAL: Failed to create WifiTask\r\n");
        while (1);
    }

    errStatus = xTaskCreate((TaskFunction_t) app_SDCardTask,
            "SDCardTask",
            1024,  // Profiled: 468 words peak. 2x+ margin. (was 5240)
            NULL,
            5,  // Pri 5: above background (2), below encoder (6). Prevents
                // encoder from starving SD writer when USB+SD both active.
            NULL);
    if (errStatus != pdTRUE) {
        LOG_E("FATAL: Failed to create SDCardTask\r\n");
        while (1);
    }

    // Dedicated iperf2 task for tight client-mode pacing (#377).  Runs at
    // pri 5 with adaptive 2 ms (active) / 50 ms (idle) cadence.  WifiTask
    // (pri 2) keeps its 5 ms cadence for streaming + SCPI dispatch paths.
    Iperf2_StartTask();
}

void APP_FREERTOS_Initialize(void) {
    /*
     * This cannot be used for initialization 
     * because the NVIC is initialized after this
     * function call
     */
}

void APP_FREERTOS_Tasks(void) {
    app_SystemInit();
    app_TasksCreate();
    while (true) {
        ADC_Tasks();
        vTaskDelay(1 / portTICK_PERIOD_MS);
    }
}

