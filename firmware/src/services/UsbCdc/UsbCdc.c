/* Execution context of this file's USB callbacks. Not uniform. Re-traced for
 * #185 on this build's interrupt-mode USBHS driver
 * (DRV_USBHS_INTERRUPT_MODE == true, configuration.h):
 *   - CDC WRITE_COMPLETE (-> UsbCdc_FinalizeWrite) and the RESET / SUSPEND /
 *     RESUME bus events: the USB ISR (vector 132, IPL1 set in plib_evic.c),
 *     via DRV_USBHS_Tasks_ISR. The driver's polled task does NOT run that
 *     path in interrupt mode (M_DRV_USBHS_Tasks_ISR expands to nothing).
 *   - CDC READ_COMPLETE: the ISR, OR synchronously inside USB_DEVICE_CDC_Read
 *     on the calling task when data is already waiting in the FIFO.
 *   - POWER_DETECTED / POWER_REMOVED: TASK context only. VBUS raises no
 *     interrupt, so the driver polls it in DRV_USBHS_Tasks (F_DRV_USBHS_Tasks),
 *     or reports it inside USB_DEVICE_EventHandlerSet on app_USBDeviceTask if
 *     VBUS is already valid. That is why those cases may vTaskDelay.
 * Other events were not individually traced; assume they may be the ISR.
 * LOG_E/LOG_I/LOG_D detect ISR context (uxInterruptNesting) and defer to a
 * queue there, so they are safe in all of these; format args are ignored in
 * ISR context (use static strings). See issue #191. */
#define LOG_LVL LOG_LEVEL_USB
#define LOG_MODULE LOG_MODULE_USB
#include "UsbCdc.h"
#include "services/streaming_profile.h"  // PB_PROFILE_COUNTERS gate +
                                          // accumulator hook declarations.
                                          // Avoid pulling in full streaming.h.

#if PB_PROFILE_COUNTERS
#include <xc.h>  // _CP0_GET_COUNT()
// CP0 timestamp captured at USB_DEVICE_CDC_Write() success, consumed at
// WRITE_COMPLETE.  Single-writer / single-reader pattern: write from the
// task-context CircularBufferToUsbWrite path, read from the ISR-context
// WRITE_COMPLETE callback.  32-bit reads/writes are atomic on PIC32MZ.
static volatile uint32_t gUsbWriteStartCycles;

// #388: called from Streaming_ClearStats() so a transfer-in-flight at
// the clear boundary doesn't leak its pre-clear interval into the new
// session's usbDmaPendingCycles accumulator.  After reset, the next
// WRITE_COMPLETE will skip the accumulate (startCycles == 0 branch in
// UsbCdc_FinalizeWrite).
void UsbCdc_Profile_ResetPendingStamp(void) {
    gUsbWriteStartCycles = 0;
}
#endif

// libraries
#include "libraries/microrl/src/microrl.h"
#include "libraries/scpi/libscpi/inc/scpi/scpi.h"

/* #1353: declared here rather than by including services/streaming.h, which
 * this file avoids (see the note at its first includes). Defined in
 * streaming.c, declared there too; the signature is pinned by
 * tools/lint/scpi_stream_gate.py. */
bool Streaming_BeginUsbErrorEcho(bool* pCounted);
bool Streaming_BeginUsbFraming(bool* pCounted);
void Streaming_ExitGatedCommand(void);

// services
#include "services/SCPI/SCPIInterface.h"
#include "services/SCPI/SCPICmdGate.h"
#include "Util/Logger.h"

/* #511: bytes confirmed transferred by the USB peripheral (WRITE_COMPLETE),
 * cumulative since boot. 64-bit so a million-year session can't wrap. */
static volatile uint64_t gUsbWireBytesSent = 0;

uint64_t UsbCdc_GetWireBytesSent(void)
{
    taskENTER_CRITICAL();
    uint64_t v = gUsbWireBytesSent;
    taskEXIT_CRITICAL();
    return v;
}

/* fw#1361: bytes of a previous opener's reply that a port reopen discarded
 * (UsbCdc_ReopenRecover): its in-flight write, counted whole, plus the bytes
 * queued behind it -- and, since #1385, USB SCPI output a command wrote after
 * its opener had gone (UsbCdc_ScpiWrite). Cumulative since boot, so a dropped
 * span is never silent (#371). Single writer, the USB task, and only through
 * UsbCdc_CountWriteDrop, whose critical section keeps a SCPI task's 64-bit
 * read (UsbCdc_GetWriteDropBytes) from tearing. */
static volatile uint64_t gUsbWriteDropBytes = 0;

static void UsbCdc_CountWriteDrop(uint64_t n) {
    taskENTER_CRITICAL();
    gUsbWriteDropBytes += n;
    taskEXIT_CRITICAL();
}

uint64_t UsbCdc_GetWriteDropBytes(void)
{
    taskENTER_CRITICAL();
    uint64_t v = gUsbWriteDropBytes;
    taskEXIT_CRITICAL();
    return v;
}

/* fw#1361: host CLEAR_FEATURE(ENDPOINT_HALT) requests on a bulk/interrupt IN
 * endpoint, counted by the USBHS driver (vendored patch, drv_usbhs.h). */
uint32_t UsbCdc_GetHostHaltClears(void)
{
    return gDrvUsbhsTxHaltClearCount;   /* aligned 32-bit load: atomic */
}

/* fw#1455: host CLEAR_FEATURE(ENDPOINT_HALT) requests on the bulk OUT
 * endpoint (the host resetting its OUT pipe), counted by the USBHS driver. */
uint32_t UsbCdc_GetHostRxHaltClears(void)
{
    return gDrvUsbhsRxHaltClearCount;   /* aligned 32-bit load: atomic */
}

/* fw#1361: port opens (DTR 0 -> 1) that aborted a previous opener's USB SD
 * reply or dropped its write or queued bytes. USB task only; aligned 32-bit. */
static volatile uint32_t gUsbReopenAborts = 0U;
uint32_t UsbCdc_GetReopenAborts(void)
{
    return gUsbReopenAborts;
}

/* #1449: USB device-layer events this application received, cumulative since
 * boot. A diagnostic only: nothing reads them to decide anything. They tell a
 * plain suspend/resume from a bus reset and re-configuration, and show a
 * CONFIGURED that never arrived. Bus events reach UsbCdc_EventHandler in the
 * USB ISR and CONFIGURED/DECONFIGURED were never traced (the context note at
 * the top of this file), so every increment goes through UsbCdc_CountEvent,
 * which is safe from either context. */
static volatile uint32_t gUsbSuspendEvents = 0U;
static volatile uint32_t gUsbResumeEvents = 0U;
static volatile uint32_t gUsbResetEvents = 0U;
static volatile uint32_t gUsbConfiguredEvents = 0U;
static volatile uint32_t gUsbDeconfiguredEvents = 0U;

/* #1449: the receive path, for the same reader (a board whose USB input has
 * stopped is still readable over TCP). Cumulative since boot, diagnostic only.
 * gUsbTaskPasses, gUsbReadSubmitFails and gUsbReadLastResult have one writer,
 * the USB task; each is one aligned 32-bit word. gUsbReadsCompleted counts
 * every READ_COMPLETE, whatever its status, through UsbCdc_CountEvent: the
 * event can arrive in the USB ISR or, for a read that completes while it is
 * being submitted, in the USB task. */
static volatile uint32_t gUsbTaskPasses = 0U;
static volatile uint32_t gUsbReadSubmitFails = 0U;
static volatile int32_t gUsbReadLastResult = (int32_t)USB_DEVICE_CDC_RESULT_OK;
static volatile uint32_t gUsbReadsCompleted = 0U;

static void UsbCdc_CountEvent(volatile uint32_t* counter) {
    if (uxInterruptNesting != 0u) {
        UBaseType_t saved = taskENTER_CRITICAL_FROM_ISR();
        (*counter)++;
        taskEXIT_CRITICAL_FROM_ISR(saved);
    } else {
        taskENTER_CRITICAL();
        (*counter)++;
        taskEXIT_CRITICAL();
    }
}

/* #1234: ms since boot when the #525 write-stall latch was last set from
 * clear, written just before the latch is set by whichever task sets it: the
 * USB task, or a SCPI task flushing through UsbCdc_FlushWriteBuffer (a stream
 * stop over TCP runs on the WiFi task). Each write is one aligned 32-bit
 * store, which is atomic on this MCU, so a reader never sees a torn value;
 * two writers racing only skew the age, and the latch itself is unchanged.
 * The age reads 0 for up to one tick after the latch is set. */
static volatile uint32_t gUsbWriteStalledSinceMs = 0;

#include "Util/StreamingBufferPool.h"
#include "Util/CoherentPool.h"
#include "HAL/BQ24297/BQ24297.h"
#include "state/data/BoardData.h"
#include "config/default/driver/usb/usbhs/src/plib_usbhs_header.h"
#include "services/sd_card_services/sd_card_manager.h"   /* fw#1361 item 4 */

#define LOG_LEVEL_LOCAL 'D'
#define UNUSED(x) (void)(x)

/**
 * Finalizes a write operation by clearing the buffer for additional content 
 */
static UsbCdcData_t gRunTimeUsbSttings __attribute__((coherent));

/* #1234: USB write state for SYST:STR:STATS?, so a client on another
 * transport (TCP) can tell, while USB is not answering, whether the #525
 * write-stall latch is set (stalled), whether a transfer is still waiting for
 * its WRITE_COMPLETE (inFlight; UsbCdc_BeginWrite sends nothing new, a SCPI
 * reply included, until it completes), and how long the latch has been set
 * (ageMs, 0 when clear). The latch clears on that WRITE_COMPLETE
 * (UsbCdc_FinalizeWrite) or on a DTR assert (SET_CONTROL_LINE_STATE). One
 * critical section, the same guard UsbCdc_GetWireBytesSent uses against the
 * WRITE_COMPLETE ISR. */
void UsbCdc_GetWriteStallState(bool* stalled, bool* inFlight, uint32_t* ageMs)
{
    taskENTER_CRITICAL();
    const bool st = gRunTimeUsbSttings.writeStalled;
    const bool fl = (gRunTimeUsbSttings.writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID);
    const uint32_t since = gUsbWriteStalledSinceMs;
    const uint32_t nowMs = (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
    taskEXIT_CRITICAL();
    *stalled = st;
    *inFlight = fl;
    *ageMs = st ? (nowMs - since) : 0U;
}
static bool UsbCdc_FinalizeWrite(UsbCdcData_t* client);
static bool UsbCdc_ReopenDropInCommand(void);
static bool UsbCdc_WaitSeesDtrEdge(UsbCdcData_t* client);   /* fw#1490 */

/* A write DMA that hasn't completed within this long means the host has
 * stopped draining the CDC IN endpoint (not a transient hiccup). #525:
 * bail out of the wait rather than block — the in-flight transfer completes
 * on its own when the host resumes reading; new stream data is dropped (and
 * counted as usbDroppedBytes by streaming's WriteWithRetry path) until then.
 * We deliberately do NOT cancel/close the transfer: cancelling disrupts the
 * host's open connection (observed as ClearCommError + reconnect). */
#define USBCDC_WRITE_STALL_MS 1000U

/* fw#1361: the CDC data IN endpoint (EP2 IN, usb_device_init_data.c
 * configuration descriptor). */
#define USBCDC_BULK_IN_EP 2U
#define USBCDC_BULK_OUT_EP 2U

/* fw#1361: abort the in-flight IRP on the CDC data IN endpoint (a port
 * reopen's drop of the previous opener's write). The driver refuses (BUSY)
 * while a USB-DMA load into the FIFO is in flight; the DMA ISR arms that
 * packet within microseconds, after which the abort can drop it with the
 * erratum-40 flush. Retry for up to ~1 ms. Task context only. */
static uint32_t UsbCdc_TxCancel(void) {
    uint32_t rc = DRV_USBHS_DEVICE_EndpointTxCancel(USBCDC_BULK_IN_EP);
    uint32_t tries = 0U;
    while ((rc == DRV_USBHS_TX_CANCEL_BUSY) && (tries < 50U)) {
        uint32_t t0 = _CP0_GET_COUNT();
        tries++;
        while ((_CP0_GET_COUNT() - t0) < 2000U) {   /* ~16 us: core timer is SYSCLK/2 */
        }
        rc = DRV_USBHS_DEVICE_EndpointTxCancel(USBCDC_BULK_IN_EP);
    }
    if (rc == DRV_USBHS_TX_CANCEL_BUSY) {
        /* Nothing was touched: the write stays in flight and completes
         * normally, to the new opener. */
        LOG_E("USB reopen abort: DMA load busy after %lu tries, write kept", (unsigned long)tries);
    }
    return rc;
}

/* #185: early wake-up for the write waits.
 *
 * UsbCdc_FinalizeWrite gives app_USBDeviceTask a direct-to-task notification
 * AFTER it clears writeTransferHandle. UsbCdc_WaitForWrite and the inner wait
 * of UsbCdc_FlushWriteBuffer block on it where they used to vTaskDelay. The
 * notification ONLY ends a wait step early:
 *   - writeTransferHandle stays the source of truth. Every wake re-checks it,
 *     then the state, then the #525 deadline, in the same order as before.
 *   - Each step is still capped at the old poll interval (5 ms / 10 ms). A
 *     wake that never comes (DTR drop, a teardown path that clears the handle
 *     without FinalizeWrite, a waiter that is not this task) therefore
 *     behaves exactly like the old vTaskDelay poll: never later.
 *   - The #525 timeouts and the writeStalled latch are untouched.
 * Do NOT swap this for a binary semaphore (tried and reverted 2026-04-08): a
 * give that lands before the take gets consumed by the wrong iteration. A
 * notification is a count latched in the waiter's TCB, and a take blocks only
 * while that count is zero, so a completion racing ahead of the take is not
 * lost. The handle re-check makes a stale one harmless.
 *
 * Slot: index 0 of app_USBDeviceTask, the only index
 * (configTASK_NOTIFICATION_ARRAY_ENTRIES == 1). Two notifiers give it, both
 * through UsbCdc_WakeUsbTask and both meaning only "re-check now":
 * UsbCdc_FinalizeWrite (#185) and, since fw#1490, the DTR handler
 * (SET_CONTROL_LINE_STATE) on either DTR edge. A DTR give is as harmless to
 * the handle check as a stale completion: it ends one wait step early. The
 * handler stores its latch (dtrOpenEdge / dtrFell) BEFORE it gives, so a give
 * that UsbCdc_WriteWaitBegin discards was for a latch the wait's first check
 * already sees (UsbCdc_WaitSeesDtrEdge). Nothing else notifies or waits on
 * this task. Keep it that way.
 *
 * Written once by UsbCdc_Initialize on app_USBDeviceTask, before any write
 * can be submitted. After that it is only read, and an aligned 32-bit load
 * is atomic on PIC32MZ, so the ISR reader needs no lock. */
static TaskHandle_t gUsbCdcTaskHandle = NULL;

/* #185: wake the USB app task if it is in a write wait. Called from
 * UsbCdc_FinalizeWrite, which on this build runs in the USB ISR (see the
 * context note at the top of this file). The task branch is defence in
 * depth: no task-context path to WRITE_COMPLETE was found, but a task API
 * called from an ISR corrupts the kernel, and a Harmony regeneration could
 * add such a path. This port has no xPortIsInsideInterrupt(), so use
 * uxInterruptNesting (raised by portSAVE_CONTEXT), as Logger.c and
 * streaming.c do. */
static void UsbCdc_WakeUsbTask(void) {
    TaskHandle_t waiter = gUsbCdcTaskHandle;
    if (waiter == NULL) {
        return;
    }
    if (uxInterruptNesting != 0u) {
        BaseType_t higherPriorityTaskWoken = pdFALSE;
        vTaskNotifyGiveFromISR(waiter, &higherPriorityTaskWoken);
        portEND_SWITCHING_ISR(higherPriorityTaskWoken);
    } else {
        (void)xTaskNotifyGive(waiter);
    }
}

/* #185: call once at the top of a write wait, BEFORE the first
 * writeTransferHandle check. Returns true if the caller is the task that
 * UsbCdc_FinalizeWrite notifies, after discarding any give left by an
 * earlier transfer that nobody waited on. The discard can never drop a real
 * completion: FinalizeWrite clears the handle BEFORE it gives, so any
 * completion discarded here reads as an INVALID handle at the next check.
 *
 * ulTaskNotifyValueClear, not xTaskNotifyStateClear. The latter resets only
 * the notify state and leaves the count, and ulTaskNotifyTake tests the
 * count, so a stale give would still end the next wait at once. */
static bool UsbCdc_WriteWaitBegin(void) {
    if (gUsbCdcTaskHandle == NULL ||
        xTaskGetCurrentTaskHandle() != gUsbCdcTaskHandle) {
        return false;   // e.g. SYST:STR:STOP over TCP flushes on app_WifiTask
    }
    (void)ulTaskNotifyValueClear(NULL, UINT32_MAX);
    return true;
}

/* #185: one step of a write wait, replacing the old vTaskDelay(pollTicks).
 * Returns when FinalizeWrite gives, or after pollTicks exactly as the old
 * poll did. A caller that is not the notified task keeps the plain delay. */
static void UsbCdc_WriteWaitStep(bool notified, TickType_t pollTicks) {
    if (notified) {
        (void)ulTaskNotifyTake(pdTRUE, pollTicks);
    } else {
        vTaskDelay(pollTicks);
    }
}

/**
 * Filters input characters to reject potentially dangerous control characters
 * Used only in normal command mode, NOT in transparent mode
 * 
 * Security rationale:
 * - Allows specific safe ESC sequences (arrow keys, home/end)
 * - Blocks dangerous terminal manipulation sequences
 * - Protects against injection of non-printable characters
 * 
 * @param ch Character to check
 * @return true if character is safe to process, false if it should be rejected
 */
static bool UsbCdc_IsCharacterSafe(UsbCdcData_t* client, uint8_t ch) {
    // State machine for ESC sequence parsing
    switch (client->escapeState) {
        case ESC_STATE_ESC:
            if (ch == '[') {
                client->escapeState = ESC_STATE_BRACKET;
                return true;  // Allow ESC[
            } else {
                client->escapeState = ESC_STATE_NONE;
                return false; // Reject other ESC sequences
            }
            
        case ESC_STATE_BRACKET:
            // Allow specific sequences after ESC[
            switch (ch) {
                case 'A':  // Up arrow
                case 'B':  // Down arrow
                case 'C':  // Right arrow
                case 'D':  // Left arrow
                case 'H':  // Home (not supported by microrl)
                case 'F':  // End (not supported by microrl)
                    client->escapeState = ESC_STATE_NONE;
                    return true;
                default:
                    client->escapeState = ESC_STATE_NONE;
                    return false; // Reject other ESC[ sequences
            }
            
        default:  // ESC_STATE_NONE
            // Allow printable ASCII characters (space through ~)
            if (ch >= 0x20 && ch <= 0x7E) {
                return true;
            }
            
            // Allow specific control characters
            switch (ch) {
                case '\r':   // Carriage return (0x0D) - end of command
                case '\n':   // Line feed (0x0A) - end of command
                case '\t':   // Tab (0x09) - may be used in commands
                case '\b':   // Backspace (0x08) - command editing
                case 0x7F:   // DEL (127) - delete character
                case 0x1B:   // ESC (27) - start of escape sequence
                    if (ch == 0x1B) {
                        client->escapeState = ESC_STATE_ESC;
                    }
                    return true;
                case 0x10:   // Ctrl+P (DLE) - command history up
                case 0x0E:   // Ctrl+N (SO) - command history down
                    return true;
                default:
                    // Reject other control characters
                    return false;
            }
    }
}

__WEAK void UsbCdc_SleepStateUpdateCB(bool state) {
    UNUSED(state);
}

__WEAK bool UsbCdc_TransparentReadCmpltCB(uint8_t* pBuff, size_t buffLen) {
    return true;
}

USB_DEVICE_CDC_EVENT_RESPONSE UsbCdc_CDCEventHandler
(
        USB_DEVICE_CDC_INDEX index,
        USB_DEVICE_CDC_EVENT event,
        void * pData,
        uintptr_t userData
        ) {
    UsbCdcData_t * pUsbCdcDataObject;
    pUsbCdcDataObject = (UsbCdcData_t *) userData;
    USB_CDC_CONTROL_LINE_STATE * controlLineStateData;

    switch (event) {
        case USB_DEVICE_CDC_EVENT_GET_LINE_CODING:

            /* This means the host wants to know the current line
             * coding. This is a control transfer request. Use the
             * USB_DEVICE_ControlSend() function to send the data to
             * host.  */

            USB_DEVICE_ControlSend(pUsbCdcDataObject->deviceHandle,
                    &pUsbCdcDataObject->deviceLineCodingData, sizeof (USB_CDC_LINE_CODING));

            break;

        case USB_DEVICE_CDC_EVENT_SET_LINE_CODING:

            /* This means the host wants to set the line coding.
             * This is a control transfer request. Use the
             * USB_DEVICE_ControlReceive() function to receive the
             * data from the host */

            USB_DEVICE_ControlReceive(pUsbCdcDataObject->deviceHandle,
                    &pUsbCdcDataObject->hostSetLineCodingData, sizeof (USB_CDC_LINE_CODING));

            break;

        case USB_DEVICE_CDC_EVENT_SET_CONTROL_LINE_STATE:

            /* This means the host is setting the control line state.
             * Read the control line state. We will accept this request
             * for now. */

            controlLineStateData = (USB_CDC_CONTROL_LINE_STATE *) pData;
            bool dtrEdge = false;               /* fw#1490 */
            {
                /* fw#1361 item 4: a 0 -> 1 DTR edge is a new opener.
                 * fw#1490: a 1 -> 0 edge is the opener leaving -- everything
                 * armed or queued then is its output. */
                bool dtrWasLow = (pUsbCdcDataObject->controlLineStateData.dtr == 0);
                bool dtrNowHigh = (controlLineStateData->dtr != 0);
                if (dtrWasLow && dtrNowHigh) {
                    gRunTimeUsbSttings.dtrOpenEdge = true;
                    dtrEdge = true;
                } else if (!dtrWasLow && !dtrNowHigh) {
                    gRunTimeUsbSttings.dtrFell = true;
                    dtrEdge = true;
                }
            }
            pUsbCdcDataObject->controlLineStateData.dtr = controlLineStateData->dtr;
            pUsbCdcDataObject->controlLineStateData.carrier = controlLineStateData->carrier;

            if (pUsbCdcDataObject->controlLineStateData.dtr == 0) {
                if (gRunTimeUsbSttings.state == USB_CDC_STATE_PROCESS) {
                    gRunTimeUsbSttings.state = USB_CDC_STATE_WAIT;
                }
                gRunTimeUsbSttings.isCdcHostConnected=0;
            } else {
                gRunTimeUsbSttings.state = USB_CDC_STATE_PROCESS;
                gRunTimeUsbSttings.isCdcHostConnected=1;
                // #525: a freshly connecting host must not inherit a stall
                // latch from a prior session that disconnected mid-stall
                // (where FinalizeWrite never ran to clear it).
                gRunTimeUsbSttings.writeStalled = false;
            }

            /* fw#1490: wake a USB-task write wait at the edge, AFTER the
             * latch and the CDC state above are stored, so the woken step
             * sees them (UsbCdc_WaitSeesDtrEdge; the state check). Nothing
             * else reacted at the moment of the edge: a wait noticed it only
             * at its next 5 ms / 10 ms step, and an armed transfer could
             * complete to the new opener meanwhile. The barrier keeps the
             * compiler from sinking those stores past the give. */
            if (dtrEdge) {
                __asm__ __volatile__ ("" ::: "memory");
                UsbCdc_WakeUsbTask();
            }

            USB_DEVICE_ControlStatus(pUsbCdcDataObject->deviceHandle, USB_DEVICE_CONTROL_STATUS_OK);

            break;

        case USB_DEVICE_CDC_EVENT_SEND_BREAK:

            /* This means that the host is requesting that a break of the
             * specified duration be sent. Read the break duration */

            pUsbCdcDataObject->breakData = ((USB_DEVICE_CDC_EVENT_DATA_SEND_BREAK *) pData)->breakDuration;
            break;

        case USB_DEVICE_CDC_EVENT_READ_COMPLETE:
        {
            /* This means that the host has sent some data*/
            USB_DEVICE_CDC_EVENT_DATA_READ_COMPLETE* readResult = (USB_DEVICE_CDC_EVENT_DATA_READ_COMPLETE*) pData;
            /* fw#1361: a read the stack terminated (bus reset, halt-clear,
             * abort) reports length = the REQUESTED size; parsing it would run
             * whatever stale bytes the buffer holds as commands. */
            pUsbCdcDataObject->readBufferLength =
                (readResult->status == USB_DEVICE_CDC_RESULT_OK) ? readResult->length : 0U;
            /* fw#1361: stamp the enumeration this data arrived in (see
             * UsbCdc_ServiceSessionReset). */
            pUsbCdcDataObject->readEpoch = pUsbCdcDataObject->sessionEpoch;
            pUsbCdcDataObject->readTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
            UsbCdc_CountEvent(&gUsbReadsCompleted);   /* #1449 */
            break;
        }
        case USB_DEVICE_CDC_EVENT_CONTROL_TRANSFER_DATA_RECEIVED:

            /* The data stage of the last control transfer is
             * complete. For now we accept all the data */

            USB_DEVICE_ControlStatus(pUsbCdcDataObject->deviceHandle, USB_DEVICE_CONTROL_STATUS_OK);
            break;

        case USB_DEVICE_CDC_EVENT_CONTROL_TRANSFER_DATA_SENT:

            /* This means the GET LINE CODING function data is valid. We dont
             * do much with this data in this demo. */
            break;

        case USB_DEVICE_CDC_EVENT_WRITE_COMPLETE:
        {
            /* This means that the data write got completed. We can schedule
             * the next write. */
            USB_DEVICE_CDC_EVENT_DATA_WRITE_COMPLETE val = *(USB_DEVICE_CDC_EVENT_DATA_WRITE_COMPLETE*) (pData);
            /* fw#1361: this event normally runs in the USB ISR. It ALSO runs
             * in TASK context, on app_USBDeviceTask, when a port reopen's
             * UsbCdc_TxCancel aborts the in-flight IRP
             * (DRV_USBHS_DEVICE_EndpointTxCancel completes it inside its
             * masked region). Then the status is ERROR (ABORTED), so the
             * 64-bit counter below is not touched; the reopen holds wMutex,
             * so no other task's UsbCdc_BeginWrite can run against
             * UsbCdc_FinalizeWrite. RTOS calls on this path, both contexts:
             * LOG_E_ONCE and UsbCdc_WakeUsbTask branch on
             * uxInterruptNesting; the PB profile accumulator is compiled out
             * (PB_PROFILE_COUNTERS 0). Nothing here takes the driver mutex
             * the abort holds or calls into the driver; keep it that way. */
            if (val.handle == pUsbCdcDataObject->writeTransferHandle) {
                /* #511: wire-confirmed bytes. Count ONLY writes the peripheral
                 * actually delivered. val.status==USB_DEVICE_CDC_RESULT_OK means
                 * the IRP COMPLETED (or COMPLETED_SHORT) and val.length is the
                 * delivered size. On ENDPOINT_HALTED / TERMINATED_BY_HOST / ERROR
                 * the Harmony CDC layer still reports val.length = irp->size
                 * (the requested length, not what went on the wire), so counting
                 * it would over-report on aborted writes (cable pull, host
                 * clear-feature). Interrupt context, single writer: plain 64-bit
                 * RMW is safe only because no other context writes this counter
                 * and this event can't preempt itself; readers snapshot via
                 * UsbCdc_GetWireBytesSent (critical section for the 64-bit read,
                 * same pattern as gTimerISRCalls). */
                if (val.status == USB_DEVICE_CDC_RESULT_OK) {
                    gUsbWireBytesSent += val.length;
                }
                // Log warning if actual transferred length differs from requested
                if (val.length != pUsbCdcDataObject->writeBufferLength) {
                    LOG_E_ONCE(LOG_ONCE_USB_WRITE_MISMATCH, "USB write length mismatch");
                }
                // Always finalize to prevent stuck state, even on partial write
                UsbCdc_FinalizeWrite(pUsbCdcDataObject);
            }
            break;
        }
        default:
            break;
    }

    return USB_DEVICE_CDC_EVENT_RESPONSE_NONE;
}

/***********************************************
 * Application USB Device Layer Event Handler.
 ***********************************************/
void UsbCdc_EventHandler(USB_DEVICE_EVENT event, void * eventData, uintptr_t context) {
    USB_DEVICE_EVENT_DATA_CONFIGURED *configuredEventData;

    switch (event) {
        case USB_DEVICE_EVENT_DECONFIGURED:
        case USB_DEVICE_EVENT_RESET:
            UsbCdc_CountEvent((event == USB_DEVICE_EVENT_RESET) ?
                    &gUsbResetEvents : &gUsbDeconfiguredEvents);   /* #1449 */
            gRunTimeUsbSttings.isConfigured = false;
            // Cable unplug / re-enumeration produces DECONFIGURED/RESET but NOT
            // a DTR-deassert SET_CONTROL_LINE_STATE, so the host-connected flag
            // would otherwise stay set after the host is gone — and
            // NanoPB_Encoder reads it directly for the streaming device_status
            // "USB connected" bit. Clear it on real teardown (stale-global audit).
            gRunTimeUsbSttings.isCdcHostConnected = 0;
            /* #127/#617: a write in flight at teardown may never get its
             * WRITE_COMPLETE (comment below), so the writeInProgress claim
             * and the transfer handle would stay set forever and wedge every
             * write after re-enumeration. Clear both here - the abandoned
             * transfer is gone with the disconnect; a late WRITE_COMPLETE for
             * the old handle no longer matches and is harmlessly ignored. */
            gRunTimeUsbSttings.writeInProgress = false;
            gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
            if (gRunTimeUsbSttings.deviceHandle != USB_DEVICE_HANDLE_INVALID) {
                gRunTimeUsbSttings.state = USB_CDC_STATE_BEGIN_CLOSE;
            }
#if PB_PROFILE_COUNTERS
            // #388: USB layer is tearing down — any in-flight DMA
            // transfer's WRITE_COMPLETE may fire after this point (or
            // not at all).  Clear the pending-cycles start timestamp so
            // a delayed event after the disconnect doesn't accumulate
            // disconnect-duration into the next session's counter.
            UsbCdc_Profile_ResetPendingStamp();
#endif
            break;
        case USB_DEVICE_EVENT_CONFIGURED:
            UsbCdc_CountEvent(&gUsbConfiguredEvents);   /* #1449 */

            /* Check the configuration. We only support configuration 1 */
            configuredEventData = (USB_DEVICE_EVENT_DATA_CONFIGURED*) eventData;
            if (configuredEventData->configurationValue == 1) {
                /* Register the CDC Device application event handler here.
                 * Note how the usbCdcData object pointer is passed as the
                 * user data */
                USB_DEVICE_CDC_EventHandlerSet(
                        USB_DEVICE_CDC_INDEX_0,
                        UsbCdc_CDCEventHandler,
                        (uintptr_t) & gRunTimeUsbSttings);

                /* fw#1361: a CONFIGURED can arrive before the USB task ran the
                 * BEGIN_CLOSE a preceding RESET requested (this store used to
                 * overwrite it), so the old session's read/write state and its
                 * undelivered backlog survived into the new one. The task
                 * discards them (sessionReset). A read handle of the old
                 * enumeration is dropped here, in the event, so a read the
                 * task submits after this point is never mistaken for it; a
                 * command already received is judged by its epoch stamp. */
                gRunTimeUsbSttings.sessionEpoch++;
                gRunTimeUsbSttings.readTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
                gRunTimeUsbSttings.sessionReset = true;
                /* fw#1361 item 4: the first DTR assert of a new enumeration is
                 * a new opener too. */
                gRunTimeUsbSttings.controlLineStateData.dtr = 0;
                /* Mark that the device is now configured */
                gRunTimeUsbSttings.state = USB_CDC_STATE_WAIT;
                gRunTimeUsbSttings.isConfigured = true;
            }
            break;

        case USB_DEVICE_EVENT_POWER_DETECTED:

            /* VBUS was detected. This event arrives in task context only, never the
             * USB ISR (VBUS is polled; see the note at the top of this file), so
             * vTaskDelay yields CPU to other tasks (does not block the system).
             *
             * 100ms delay: lets the RC low-pass filter on the VBUS sense line
             * settle before we attach. Previously 1000ms to wait for BQ24297
             * DPDM detection; reduced now that ManageIINLIM handles IINLIM
             * independently via I2C.
             *
             * Re-check isVbusDetected after the delay in case POWER_REMOVED
             * fired while we were waiting (cable yanked during settle). */
            gRunTimeUsbSttings.isVbusDetected = true;
            gRunTimeUsbSttings.isConfigured = false;

            vTaskDelay(pdMS_TO_TICKS(100));
            if (gRunTimeUsbSttings.isVbusDetected &&
                gRunTimeUsbSttings.deviceHandle != USB_DEVICE_HANDLE_INVALID) {
                USB_DEVICE_Attach(gRunTimeUsbSttings.deviceHandle);
            }
            break;

        case USB_DEVICE_EVENT_POWER_REMOVED:
        {
            /* VBUS Sag vs Real Removal Detection:
             *
             * Power sag: Internal power rail transitions can cause VBUS to
             * momentarily sag from ~5V to ~4V, triggering a false removal event.
             * VBUS recovers within ~20ms for sag events.
             *
             * Real removal: The low-pass RC filter on VBUS into the PIC32 causes
             * the voltage to discharge over 20-50ms when power is unplugged.
             *
             * Solution: If VBUS is still elevated, wait 50ms for the RC filter
             * to discharge and re-check. If VBUS recovered, it was a sag. If
             * VBUS dropped, it was a real removal. */
            USBHS_VBUS_LEVEL vbusLevel = PLIB_USBHS_VBUSLevelGet(USBHS_ID_0);

            if (vbusLevel >= USBHS_VBUS_BELOW_VBUSVALID) {
                /* VBUS still elevated - wait for RC filter discharge */
                vTaskDelay(pdMS_TO_TICKS(50));
                vbusLevel = PLIB_USBHS_VBUSLevelGet(USBHS_ID_0);

                if (vbusLevel >= USBHS_VBUS_BELOW_VBUSVALID) {
                    /* VBUS recovered - power sag, not real removal */
                    break;
                }
            }

            /* VBUS truly removed */
            gRunTimeUsbSttings.isVbusDetected = false;
            gRunTimeUsbSttings.isConfigured = false;
            gRunTimeUsbSttings.isCdcHostConnected = 0;  // host gone (stale-global audit)
            if (gRunTimeUsbSttings.deviceHandle != USB_DEVICE_HANDLE_INVALID) {
                USB_DEVICE_Detach(gRunTimeUsbSttings.deviceHandle);
            }
            break;
        }

        case USB_DEVICE_EVENT_SUSPENDED:
            // Transfer handles become invalid during suspend - host stops all transfers
            // Current implementation transitions to WAIT state which will re-establish transfers
            UsbCdc_CountEvent(&gUsbSuspendEvents);   /* #1449 */
            UsbCdc_SleepStateUpdateCB(true);
            gRunTimeUsbSttings.state = USB_CDC_STATE_WAIT;
            break;
        case USB_DEVICE_EVENT_RESUMED:
            // Suspend/resume only occurs after device is configured and enumerated
            UsbCdc_CountEvent(&gUsbResumeEvents);   /* #1449 */
            UsbCdc_SleepStateUpdateCB(false);
            gRunTimeUsbSttings.state = USB_CDC_STATE_WAIT;
            break;
        case USB_DEVICE_EVENT_ERROR:
            // Some errors may be non-fatal (transient bus errors, CRC errors)
            // but conservative approach is to reset the interface
            gRunTimeUsbSttings.isConfigured = false;
            gRunTimeUsbSttings.isCdcHostConnected = 0;  // host link reset (stale-global audit)
            /* #127/#617: mirror the DECONFIGURED/RESET clear - a write in
             * flight when this error resets the interface may never get its
             * WRITE_COMPLETE, so release the claim and the transfer handle
             * here or writeInProgress stays stuck true and wedges every write
             * once the interface is re-established. */
            gRunTimeUsbSttings.writeInProgress = false;
            gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
            gRunTimeUsbSttings.state = USB_CDC_STATE_BEGIN_CLOSE;
            break;
        default:
            break;
    }
}

int UsbCdc_Wrapper_Write(uint8_t* buf, uint32_t len) {
    // Validate length against buffer size to prevent overflow
    if (len == 0 || len > gRunTimeUsbSttings.dmaWriteBufferSize) {
        LOG_D("USB write: invalid length %lu", (unsigned long)len);
        return -1;  // Invalid length
    }

    // Validate buffer pointer to prevent null dereference
    if (buf == NULL) {
        LOG_E("USB write: NULL buffer");
        return -1;  // Invalid buffer pointer
    }

    // Ensure device is configured before attempting write
    if (gRunTimeUsbSttings.state != USB_CDC_STATE_PROCESS) {
        LOG_D("USB write: not ready (state=%d)", gRunTimeUsbSttings.state);
        return -1;  // USB not configured/ready
    }

    // Begin atomic section to prevent race conditions with concurrent writes
    taskENTER_CRITICAL();

    /* #1385 (audit r5): the arm decision is taken here, inside a critical
     * section the DTR handler cannot enter -- it runs in the USB interrupt, at
     * priority 1, below configMAX_SYSCALL_INTERRUPT_PRIORITY. With a reopen
     * latched nothing is armed and nothing is taken from the queue, so the
     * previous opener's bytes stay queued for UsbCdc_ServiceReopenEdge to drop
     * and count. UsbCdc_BeginWrite's own check runs earlier, before it waits
     * for wMutex, and an edge can land after it; this one cannot be passed by
     * an edge. An edge after it is the in-flight case: the transfer armed
     * below may complete to the next opener -- at most one dmaWriteBufferSize
     * of the previous opener's output. */
    if (gRunTimeUsbSttings.dtrOpenEdge) {
        taskEXIT_CRITICAL();
        return 0;
    }

    // Check if previous write is still pending to prevent buffer corruption.
    // #127: writeInProgress closes the TOCTOU window - the handle reads
    // INVALID between this critical section and the driver call assigning
    // it, so the handle alone can't exclude a concurrent writer.
    if (gRunTimeUsbSttings.writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID ||
        gRunTimeUsbSttings.writeInProgress) {
        taskEXIT_CRITICAL();
        LOG_D("USB write: previous transfer pending");
        return -1;  // Previous write still in progress
    }
    gRunTimeUsbSttings.writeInProgress = true;
    gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;

    taskEXIT_CRITICAL();

    /* #1723: the copy runs OUTSIDE the critical section. Inside it, the copy
     * into this uncached buffer masked interrupts for ~22 ns per byte, and in a
     * USB-only auto layout the buffer is nearly the whole coherent pool, so
     * after a host read pause one copy took 57 KB and 1.27 ms (measured): over
     * ten sample periods at 8533 Hz. The streaming timer then lost ticks
     * outright (one flag, one ISR) and the EOS task and scan missed periods.
     *
     * The critical section only has to cover the claim decision (dtrOpenEdge,
     * the handle and writeInProgress above), which the USB interrupt also
     * touches. The buffer, its size and the ring this copy reads from are
     * owned by wMutex, which every caller holds here: this function is
     * reached only as wCirbuf's callback from UsbCdc_BeginWrite's
     * CircularBuf_ProcessBytes, under wMutex. Everything else that changes
     * them takes wMutex too: UsbCdc_DmaSwapAcquire/Commit (pointer and size),
     * UsbCdc_SetWriteBuffer, UsbCdc_AddToRing, UsbCdc_WriteToBufferUnless and
     * UsbCdc_ReopenDropWrites (the ring). What can run during the copy
     * without wMutex -- the DECONFIGURED/RESET/ERROR events, the USB task's
     * teardown, the DTR latch, a late WRITE_COMPLETE (ignored unless its
     * handle matches, and ours is INVALID until the driver call) -- changes
     * only flags and handles, never the buffer, and could already land
     * between the critical section and the driver call below. */
    memcpy(gRunTimeUsbSttings.dmaWriteBuffer, buf, (size_t)len);
    gRunTimeUsbSttings.writeBufferLength = len;

    // Call USB driver outside critical section (may block/take time)
    USB_DEVICE_CDC_RESULT writeResult = USB_DEVICE_CDC_Write(USB_DEVICE_CDC_INDEX_0,
            &gRunTimeUsbSttings.writeTransferHandle,
            gRunTimeUsbSttings.dmaWriteBuffer,
            len,
            USB_DEVICE_CDC_TRANSFER_FLAGS_DATA_COMPLETE);

#if PB_PROFILE_COUNTERS
    // #388: stamp the start time only on successful submission so a
    // failed Write() doesn't pollute the pending-cycles accumulator.
    // Race note: WRITE_COMPLETE ISR can fire before this store retires,
    // but that's OK — the ISR reads writeTransferHandle invalid first
    // and skips the accumulator unless gUsbWriteStartCycles is nonzero
    // (the test below).  Single-writer single-reader pattern, no need
    // for a critical section on a 32-bit value.
    if (writeResult == USB_DEVICE_CDC_RESULT_OK) {
        gUsbWriteStartCycles = _CP0_GET_COUNT();
    }
#endif

    if (writeResult != USB_DEVICE_CDC_RESULT_OK) {
        LOG_E("USB CDC write API failed");
        // Write failed - ensure handle is invalid (atomic update)
        taskENTER_CRITICAL();
        gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
        gRunTimeUsbSttings.writeBufferLength = 0;
        gRunTimeUsbSttings.writeInProgress = false;   /* #127: release claim */
        taskEXIT_CRITICAL();
#if PB_PROFILE_COUNTERS
        // #388: ensure no stale start cycles linger after a partial
        // failure (the conditional set above only runs on OK, but if
        // a prior successful write left a value and was canceled
        // before WRITE_COMPLETE could fire, this is the path that
        // would observe it next.)
        UsbCdc_Profile_ResetPendingStamp();
#endif
        return -1;
    }

    // Success: report bytes accepted for transfer
    // Note: Don't check if handle is still valid here - the write complete interrupt
    // can fire so fast that UsbCdc_FinalizeWrite already reset it to INVALID
    return (int)len;
}

/**
 * Enqueues client data for writing 
 */
static bool UsbCdc_BeginWrite(UsbCdcData_t* client) {

    USB_DEVICE_CDC_RESULT writeResult = USB_DEVICE_CDC_RESULT_OK;

    if (client->state != USB_CDC_STATE_PROCESS) {
        LOG_D("USB BeginWrite: not in PROCESS state");
        return false;
    }

    /* #1385: submit nothing while a reopen is latched. Every byte queued then
     * is the previous opener's -- UsbCdc_ServiceReopenEdge clears the latch
     * before each dispatch, so the new opener has queued nothing yet -- and
     * this is the one function that hands queued bytes to the host: the #572
     * pump in UsbCdc_ScpiWrite, the submit after SCPI_Input, UsbCdc_PumpWrite,
     * UsbCdc_FlushWriteBuffer and UsbCdc_ProcessState all come here. On the
     * USB task those bytes are dropped and counted now; on any other task they
     * stay queued, unsent, until the USB task's next edge service drops them.
     * Nothing to send is success to every caller. This check runs before the
     * wMutex wait, so an edge can land after it; UsbCdc_Wrapper_Write
     * re-checks the latch inside the critical section where it decides to
     * arm, and refuses (audit r5). A transfer armed before the edge may still
     * complete to the next opener -- at most one dmaWriteBufferSize; it cannot
     * be zero, because a host can read an armed transfer before it raises DTR,
     * which is the only reopen signal the device sees. Where the USB task
     * reaches UsbCdc_ReopenDropWrites first, that write is cancelled and
     * counted whole. */
    if (client->dtrOpenEdge) {
        if (UsbCdc_CallerIsUsbTask()) {
            (void)UsbCdc_ReopenDropInCommand();
        }
        return true;
    }

    // make sure there is no write transfer in progress
    if (client->writeTransferHandle == USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
        xSemaphoreTake(client->wMutex, portMAX_DELAY);
        if (CircularBuf_NumBytesAvailable(&client->wCirbuf) > 0) {
#if PB_PROFILE_COUNTERS
            uint32_t dcStart = _CP0_GET_COUNT();
            CircularBuf_ProcessBytes(&client->wCirbuf, NULL, client->dmaWriteBufferSize, &writeResult);
            Streaming_AddProfileSample_DmaCopy(_CP0_GET_COUNT() - dcStart);
#else
            CircularBuf_ProcessBytes(&client->wCirbuf, NULL, client->dmaWriteBufferSize, &writeResult);
#endif
        } else {
            // No data to write, return true (success - nothing to do)
            xSemaphoreGive(client->wMutex);
            return true;
        }
        xSemaphoreGive(client->wMutex);

        // CircularBuffer callback now returns bytes written (>= 0) on success, < 0 on error
        // Handle errors
        if (writeResult < 0) {
            switch (writeResult) {
                case USB_DEVICE_CDC_RESULT_ERROR_INSTANCE_NOT_CONFIGURED:
                case USB_DEVICE_CDC_RESULT_ERROR_INSTANCE_INVALID:
                case USB_DEVICE_CDC_RESULT_ERROR_PARAMETER_INVALID:
                case USB_DEVICE_CDC_RESULT_ERROR_ENDPOINT_HALTED:
                case USB_DEVICE_CDC_RESULT_ERROR_TERMINATED_BY_HOST:
                    // Reset the interface
                    gRunTimeUsbSttings.state = USB_CDC_STATE_BEGIN_CLOSE;
                    return false;

                case USB_DEVICE_CDC_RESULT_ERROR_TRANSFER_SIZE_INVALID: // Bad input (GIGO)
                    SYS_DEBUG_MESSAGE(SYS_ERROR_ERROR, "Bad USB write size");
                    return false;
                case USB_DEVICE_CDC_RESULT_ERROR_TRANSFER_QUEUE_FULL: // Too many pending requests. Just wait.
                case USB_DEVICE_CDC_RESULT_ERROR: // Concurrency issue. Just wait.
                default:
                    // No action
                    return false;
            }
        }

        // Success: callback returned bytes written (>= 0)
        return true;
    }

    // writeTransferHandle != INVALID — prior DMA still in flight.  See
    // the USB_CDC_STATE_PROCESS caller for the actual idle-count
    // instrumentation (it gates BeginWrite on the same handle check, so
    // counting here is unreachable — Qodo finding #3).
    return false;
}

/**
 * Waits for a write operation to complete
 */
static bool UsbCdc_WaitForWrite(UsbCdcData_t* client) {
    if (client->state != USB_CDC_STATE_PROCESS) {
        return false;
    }

    // #525: if a prior wait already detected a host-read stall, bail immediately
    // (drop) instead of burning the full timeout again. We do NOT read
    // writeTransferHandle here: the stalled in-flight transfer completes on its
    // own when the host resumes draining, firing the WRITE_COMPLETE ISR →
    // UsbCdc_FinalizeWrite, which clears this latch — independent of whether we
    // attempt a write. So the next call after the host resumes sees writeStalled
    // == false, skips this branch, and proceeds normally. (volatile writeStalled
    // is the single completion signal; no non-volatile handle poll needed.)
    if (client->writeStalled) {
        return false;
    }

    // #185: arm the write-complete wake-up BEFORE the first handle check
    // (see UsbCdc_WriteWaitBegin for why that order matters).
    bool notified = UsbCdc_WriteWaitBegin();

    TickType_t start = xTaskGetTickCount();
    while (client->writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
        if (UsbCdc_WaitSeesDtrEdge(client)) {   /* fw#1490 */
            return false;
        }
        if (client->state != USB_CDC_STATE_PROCESS) {
            return false;
        }
        // #525: this loop was UNBOUNDED — when the host stops draining the CDC
        // IN endpoint the in-flight DMA never completes, so this blocked
        // forever, starving the whole USB task (the OUT endpoint too) and
        // hard-wedging the device. Bound it and bail without cancelling: the
        // transfer completes on its own once the host resumes reading, the task
        // stays responsive, and new stream data is dropped+counted meanwhile.
        // The connection is never disrupted (throttle-and-drop, not close).
        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(USBCDC_WRITE_STALL_MS)) {
            if (!client->writeStalled) {   // #1234: time the latch from clear
                gUsbWriteStalledSinceMs = (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
            }
            client->writeStalled = true;  // #525: latch — see field doc
            LOG_E_ONCE(LOG_ONCE_USB_WRITE_STUCK,
                       "USB write stalled (host not reading) - dropping until drained");
            return false;
        }
        // #185: was vTaskDelay(pdMS_TO_TICKS(5)). Same 5 ms cap, but returns
        // as soon as UsbCdc_FinalizeWrite reports the transfer done.
        UsbCdc_WriteWaitStep(notified, pdMS_TO_TICKS(5));
    }

    return true;
}

/**
 * Finalizes a write operation by clearing the buffer for additional content 
 */
static bool UsbCdc_FinalizeWrite(UsbCdcData_t* client) {
#if PB_PROFILE_COUNTERS
    // #388: accumulate wire-time per DMA transfer.  This runs in ISR
    // context (WRITE_COMPLETE event) — accumulator uses FROM_ISR variant.
    // Guard against gUsbWriteStartCycles being zero (which means the
    // start was never captured, e.g. on initial pre-stream FinalizeWrite
    // calls — produces a single junk reading otherwise).
    uint32_t startCycles = gUsbWriteStartCycles;
    if (startCycles != 0) {
        Streaming_AddProfileSample_DmaPending_FromISR(_CP0_GET_COUNT() - startCycles);
        gUsbWriteStartCycles = 0;
    }
#endif
    client->writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    client->writeBufferLength = 0;
    client->writeInProgress = false;   /* #127: release claim on completion */
    // #525: a completed transfer means the host resumed draining the IN
    // endpoint — clear the stall latch so the next write proceeds normally
    // instead of being dropped by the early-bail in WaitForWrite.
    client->writeStalled = false;
    /* #185: wake a write wait early. MUST stay after the stores above:
     * UsbCdc_WriteWaitBegin may discard a give, and that is safe only because
     * the handle already reads INVALID by the time the give can be seen. The
     * barrier stops the compiler sinking the non-volatile handle store past
     * the notify. LTO is off today, so the out-of-line kernel call alone
     * would do, but that is not a property of this file. */
    __asm__ __volatile__ ("" ::: "memory");
    UsbCdc_WakeUsbTask();
    return true;
}

/**
 * Starts listening for a read
 */
static bool UsbCdc_BeginRead(UsbCdcData_t* client) {
    if (client->state != USB_CDC_STATE_PROCESS) {
        return false;
    }
    // Schedule the next read
    if (gRunTimeUsbSttings.readTransferHandle ==
            USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID &&
            gRunTimeUsbSttings.readBufferLength == 0) {
        USB_DEVICE_CDC_RESULT readResult = USB_DEVICE_CDC_Read(
                USB_DEVICE_CDC_INDEX_0,
                &gRunTimeUsbSttings.readTransferHandle,
                client->readBuffer, USBCDC_RBUFFER_SIZE);

        /* #1449: diagnostic only */
        gUsbReadLastResult = (int32_t)readResult;
        if (readResult != USB_DEVICE_CDC_RESULT_OK) {
            gUsbReadSubmitFails++;
        }

        switch (readResult) {
            case USB_DEVICE_CDC_RESULT_OK:
                // Normal operation
                break;

            case USB_DEVICE_CDC_RESULT_ERROR_INSTANCE_NOT_CONFIGURED:
            case USB_DEVICE_CDC_RESULT_ERROR_INSTANCE_INVALID:
            case USB_DEVICE_CDC_RESULT_ERROR_PARAMETER_INVALID:
            case USB_DEVICE_CDC_RESULT_ERROR_ENDPOINT_HALTED:
            case USB_DEVICE_CDC_RESULT_ERROR_TERMINATED_BY_HOST:
                // Reset the interface
                gRunTimeUsbSttings.state = USB_CDC_STATE_BEGIN_CLOSE;
                return false;

            case USB_DEVICE_CDC_RESULT_ERROR_TRANSFER_SIZE_INVALID: // Bad input (GIGO)
                SYS_DEBUG_MESSAGE(SYS_ERROR_ERROR, "Bad USB read size");
                return false;
            case USB_DEVICE_CDC_RESULT_ERROR_TRANSFER_QUEUE_FULL: // Too many pending requests. Just wait.
            case USB_DEVICE_CDC_RESULT_ERROR: // Concurrency issue. Just wait. 
            default:
                // No action
                return false;
        }

        if (gRunTimeUsbSttings.readTransferHandle ==
                USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
            SYS_DEBUG_MESSAGE(SYS_ERROR_ERROR, "Non-error w/ invalid transfer handle");
            return false;
        }
    }

    return true;

}

/**
 * Case-insensitive byte-by-byte compare. Returns true if all n bytes match
 * (treating ASCII A-Z and a-z as equal).
 */
static bool UsbCdc_CaseInsensitiveMatch(const char* p, const uint8_t* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        char pc = p[i];
        char bc = (char)b[i];
        if (pc >= 'A' && pc <= 'Z') pc = (char)(pc - 'A' + 'a');
        if (bc >= 'A' && bc <= 'Z') bc = (char)(bc - 'A' + 'a');
        if (pc != bc) return false;
    }
    return true;
}

/**
 * SCPI-aware keyword match for the transparent-mode escape detector.
 *
 * Matches libscpi's `matchPattern` semantics (see firmware/src/libraries/scpi/
 * libscpi/src/utils.c around line 478): for each colon/space-separated
 * keyword in the pattern, accept EITHER the full keyword OR the required
 * (leading-uppercase) prefix only — nothing in between. This is stricter
 * than IEEE 488.2's "continuous prefix of optional tail" interpretation
 * but matches libscpi exactly, so the escape detector never consumes
 * bytes that the SCPI parser would later reject (which would leave
 * transparent mode active and silently drop the user's bytes).
 *
 * Patterns with mid-keyword uppercase (e.g. "SetTransparentMode") are
 * handled correctly: only "S" (required prefix) and "SetTransparentMode"
 * (full) match — NOT "Set" or "SetTrans". libscpi's
 * patternSeparatorShortPos cuts the keyword at the first lowercase letter,
 * so "S" is the short form. We mirror that.
 *
 * @param pattern Canonical pattern, e.g. "SYSTem:USB:TRANSparent:MODE 0".
 *                ':' and ' ' are keyword separators; digits and other
 *                non-letter bytes are required literals.
 * @param buf     The raw read buffer (no NUL terminator required).
 * @param bufLen  Number of valid bytes in buf to consider.
 *
 * @return Number of buf bytes consumed by a successful match (>0), or 0
 *         if no valid SCPI abbreviation of pattern matches a prefix of buf.
 *
 * Examples for pattern "SYSTem:USB:TRANSparent:MODE 0":
 *   "SYST:USB:TRANS:MODE 0"           → matches (short form for each keyword)
 *   "SYSTem:USB:TRANSparent:MODE 0"   → matches (full form for each keyword)
 *   "syst:usb:trans:mode 0"           → matches (case-insensitive)
 *   "SYSTE:USB:TRANS:MODE 0"          → REJECTED (partial optional tail)
 *   "SYSTm:USB:TRANS:MODE 0"          → REJECTED (skipped 'e' but used 'm')
 */
/**
 * Separator characters between SCPI keywords and between header and
 * parameter. We accept ' ' but NOT '\t' here, even though libscpi's
 * lexer treats them as equivalent whitespace, because USB CDC packets
 * may be delivered in chunks at TAB boundaries (the host driver flushes
 * on whitespace) — that splits "cmd\t0\r" across two reads, and the
 * detector is stateless per-call so a fragment never matches. Users
 * who need tab-separated SCPI must use normal mode (where microrl
 * accumulates input across reads). The full PuTTY workflow in the
 * utilities README only uses space, so this is a non-issue in practice.
 */
static bool UsbCdc_IsScpiSeparator(char c) {
    return c == ':' || c == ' ';
}

static size_t UsbCdc_ScpiKeywordMatch(const char* pattern, const uint8_t* buf, size_t bufLen) {
    size_t pi = 0;
    size_t bi = 0;

    while (pattern[pi] != '\0') {
        char pc = pattern[pi];
        bool is_keyword_start = (pc >= 'A' && pc <= 'Z') || (pc >= 'a' && pc <= 'z');

        if (!is_keyword_start) {
            // Required literal byte (':', ' ', digit, etc.) — must match exactly.
            if (bi >= bufLen) return 0;
            if (buf[bi] != pc) return 0;
            ++pi; ++bi;
            continue;
        }

        // Find end of this keyword in the pattern (next ':' / ' ' / '\0').
        // (Pattern strings here are author-controlled and use ' ', not '\t'.)
        size_t kw_start = pi;
        while (pattern[pi] != '\0' && pattern[pi] != ':' && pattern[pi] != ' ') {
            ++pi;
        }
        size_t kw_full_len = pi - kw_start;

        // Short form = leading uppercase run (mirrors libscpi's
        // patternSeparatorShortPos: stop at first lowercase letter).
        size_t kw_short_len = 0;
        while (kw_short_len < kw_full_len &&
               pattern[kw_start + kw_short_len] >= 'A' &&
               pattern[kw_start + kw_short_len] <= 'Z') {
            ++kw_short_len;
        }
        if (kw_short_len == 0) {
            // Pattern keyword without leading uppercase — reject (malformed).
            return 0;
        }

        // After matching, the next byte in buf must be a keyword separator
        // (':' or ' ' — see UsbCdc_IsScpiSeparator), or end-of-input, or a
        // line terminator ('\r', '\n'). Letter/digit immediately after means
        // buf has more characters than the matched form claimed —
        // partial-match rejection.
        bool matched = false;
        if (bufLen - bi >= kw_full_len &&
            UsbCdc_CaseInsensitiveMatch(&pattern[kw_start], &buf[bi], kw_full_len)) {
            char next = (bi + kw_full_len < bufLen) ? (char)buf[bi + kw_full_len] : '\0';
            if (UsbCdc_IsScpiSeparator(next) || next == '\0' || next == '\r' || next == '\n') {
                bi += kw_full_len;
                matched = true;
            }
        }
        if (!matched && bufLen - bi >= kw_short_len &&
            UsbCdc_CaseInsensitiveMatch(&pattern[kw_start], &buf[bi], kw_short_len)) {
            char next = (bi + kw_short_len < bufLen) ? (char)buf[bi + kw_short_len] : '\0';
            if (UsbCdc_IsScpiSeparator(next) || next == '\0' || next == '\r' || next == '\n') {
                bi += kw_short_len;
                matched = true;
            }
        }
        if (!matched) return 0;
    }
    return bi;
}

/**
 * Called to complete a read operation, feeding data to the rest of the system
 */
static bool UsbCdc_FinalizeRead(UsbCdcData_t* client) {
    // Escape-hatch command(s) accepted while transparent mode is active.
    // The SCPI parser is bypassed in transparent mode, so the alias table
    // can't help us here — the raw detector must accept BOTH the legacy
    // and the new canonical command names directly, including any valid
    // SCPI keyword abbreviations of either. Up to 2 terminating chars
    // (\r, \r\n) are tolerated after the matched command (PuTTY sends \r,
    // others send \r\n).
    //
    // Listed in canonical form; UsbCdc_ScpiKeywordMatch handles all valid
    // abbreviations and case variants per IEEE 488.2 keyword rules.
    static const char* const UNSET_TRANSPARENT_FORMS[] = {
        "SYSTem:USB:TRANSparent:MODE 0",  // canonical (#311 round 3)
        "SYSTem:USB:SetTransparentMode 0",  // legacy alias
    };

    if (client->readBufferLength > 0) {
        if (client->isTransparentModeActive == 0) {
            for (size_t i = 0; i < client->readBufferLength; ++i) {
                // Filter out potentially dangerous characters
                if (UsbCdc_IsCharacterSafe(client, client->readBuffer[i])) {
                    microrl_insert_char(&client->console, client->readBuffer[i]);
                } else {
                    // Silently reject unsafe characters to avoid information disclosure
                    // Character filtering is documented in the system design
                }
            }
            client->readBufferLength = 0;
            return true;
        } else {
            // IMPORTANT: Transparent mode should NOT filter characters.
            // This mode is used for raw binary data passthrough (e.g.,
            // firmware updates). Filtering would corrupt the data stream.
            //
            // Try each accepted escape form. The escape path triggers ONLY
            // when the matched command is followed by 0/1/2 actual CR/LF
            // bytes — checking length alone is unsafe in transparent mode
            // because any 2 random binary bytes following a coincidental
            // command-prefix would otherwise silently drop into the escape
            // path and be lost to the binary passthrough.
            for (size_t k = 0; k < (sizeof(UNSET_TRANSPARENT_FORMS) / sizeof(UNSET_TRANSPARENT_FORMS[0])); ++k) {
                size_t consumed = UsbCdc_ScpiKeywordMatch(
                    UNSET_TRANSPARENT_FORMS[k],
                    client->readBuffer, client->readBufferLength);
                if (consumed == 0) continue;

                size_t trailing = client->readBufferLength - consumed;
                // Require at least one explicit terminator: trailing==0 means
                // the keyword landed at end-of-buffer with no CR/LF, which is
                // not a real line. trailing>2 means more bytes follow than a
                // CR+LF pair — likely raw payload, not a clean exit.
                if (trailing == 0 || trailing > 2) continue;

                // Validate trailing bytes are actual terminators (CR or LF).
                bool terminators_ok = true;
                for (size_t t = 0; t < trailing; ++t) {
                    uint8_t b = client->readBuffer[consumed + t];
                    if (b != '\r' && b != '\n') {
                        terminators_ok = false;
                        break;
                    }
                }
                if (!terminators_ok) continue;

                // Match confirmed. Forward the matched bytes to the SCPI
                // parser via microrl, supplying canonical \n\r terminators
                // (the SCPI parser will then recognize the command — alias
                // or canonical, abbreviated or full — and route it to
                // SCPI_UsbSetTransparentMode).
                for (size_t i = 0; i < consumed; ++i) {
                    microrl_insert_char(&client->console, (char)client->readBuffer[i]);
                }
                microrl_insert_char(&client->console, '\n');
                microrl_insert_char(&client->console, '\r');
                client->readBufferLength = 0;
                return true;
            }
            // #575: clear readBufferLength on BOTH outcomes. If the transparent
            // consumer DECLINES (returns false), leaving readBufferLength > 0
            // permanently un-arms the next CDC read — UsbCdc_BeginRead gates on
            // readBufferLength == 0 — producing the enumerated-but-CDC-dead
            // wedge. Drop the declined buffer and re-arm the control channel
            // rather than wedge it. (Default CB returns true, so normal
            // operation is unchanged; this only affects an override that
            // declines.) The caller ignores this return value.
            bool consumed = UsbCdc_TransparentReadCmpltCB(client->readBuffer, client->readBufferLength);
            client->readBufferLength = 0;
            if (!consumed) {
                // #575: surface a persistently-declining transparent consumer
                // (one-shot so it can't flood). The buffer was dropped to keep
                // the CDC read armed — losing it beats wedging the channel.
                LOG_E_ONCE(LOG_ONCE_USB_TRANSPARENT_DECLINE,
                           "USB transparent read declined; buffer dropped to re-arm CDC");
            }
            return true;   // always finalize: buffer cleared + read re-armed (caller ignores this)
        }
    }
    return false;

}

size_t UsbCdc_WriteBuffFreeSize(UsbCdcData_t* client) {
    if (client == NULL) {
        client = &gRunTimeUsbSttings;
    }
    if (gRunTimeUsbSttings.state != USB_CDC_STATE_PROCESS)
        return 0;
    
    // Must protect circular buffer access with mutex
    xSemaphoreTake(client->wMutex, portMAX_DELAY);
    size_t freeSize = CircularBuf_NumBytesFree(&client->wCirbuf);
    xSemaphoreGive(client->wMutex);
    
    return freeSize;
}

/* #1641 (via #1621): the USB write ring's low-water mark -- the least free
 * space a STREAM write saw, under wMutex, after its add or on an add refused
 * for space (the ring at its fullest). UINT32_MAX = no stream write has reached
 * the ring since the last reset. Only the stream producer
 * (UsbCdc_WriteStreamToBuffer) is measured (fw#1643 r2): SCPI replies, echo
 * and SD:GET chunks share the ring, so they still show as space a later stream
 * write did not find, but a reply after STOP -- or into the idle-sized ring an
 * SD:GET re-partitions to -- cannot move the finished session's mark. So the
 * value freezes when the stream stops, like every other STR:STATS? field. A
 * try-lock refusal is not recorded: it says the mutex was busy, not that the
 * ring was full. Written in a critical section, only for a new minimum; read
 * as one aligned 32-bit load.
 *
 * The reset takes no mutex (STATS:CLEar runs mid-stream, fw#1643 r1): it bumps
 * gUsbRingEpoch in the same critical section. Each producer reads the epoch
 * right after its wMutex take, before any free-space reading, and the note
 * stores only if the epoch is unchanged -- so a reading taken before a reset
 * is never recorded after it. volatile: read outside a critical section, and
 * the compiler must not move that read past the free-space call. */
static uint32_t gUsbRingMinFree = UINT32_MAX;
static volatile uint32_t gUsbRingEpoch = 0u;

static void UsbCdc_NoteRingFree(const UsbCdcData_t* client, size_t freeBytes, uint32_t epoch) {
    if (client != &gRunTimeUsbSttings) {
        return;
    }
    /* Clamped to INT32_MAX: the getter returns it as int32_t, and the
     * sentinel UINT32_MAX can never be a reading. Rings are <= 128 KB. */
    uint32_t f = (freeBytes > (size_t)INT32_MAX)
                     ? (uint32_t)INT32_MAX : (uint32_t)freeBytes;
    if (f < gUsbRingMinFree) {
        taskENTER_CRITICAL();
        if ((epoch == gUsbRingEpoch) && (f < gUsbRingMinFree)) {
            gUsbRingMinFree = f;
        }
        taskEXIT_CRITICAL();
    }
}

int32_t UsbCdc_GetRingMinFreeBytes(void) {
    uint32_t f = gUsbRingMinFree;
    return (f == UINT32_MAX) ? -1 : (int32_t)f;
}

void UsbCdc_ResetRingMetrics(void) {
    /* A critical section only: never blocks, so it is safe mid-stream. */
    taskENTER_CRITICAL();
    gUsbRingMinFree = UINT32_MAX;
    gUsbRingEpoch++;
    taskEXIT_CRITICAL();
}

/* The one add-to-ring body. `measure` is true only for the stream producer
 * (UsbCdc_WriteStreamToBuffer): see gUsbRingMinFree. */
static size_t UsbCdc_AddToRing(UsbCdcData_t* client, const char* data, size_t len, bool measure) {
#if PB_PROFILE_COUNTERS
    uint32_t wbStart = _CP0_GET_COUNT();
#endif
    if (client == NULL) {
        client = &gRunTimeUsbSttings;
    }

    if (len == 0) return 0;

    // Non-blocking check for buffer space
    // Use try-lock (timeout=0) to keep function truly non-blocking
    // If mutex is busy or buffer is full, return 0 immediately
    if (xSemaphoreTake(client->wMutex, 0) != pdTRUE) {
        return 0;  // Mutex busy, can't write now
    }
    const uint32_t ringEpoch = gUsbRingEpoch;   /* #1641: before any free-space reading */

    // All-or-nothing: only write if full packet fits. Prevents convoy effect
    // where tiny partial writes burn CPU on mutex cycles. Callers retry via
    // Streaming_WriteWithRetry — no data loss.
    size_t currentFree = CircularBuf_NumBytesFree(&client->wCirbuf);
    if (currentFree < len) {
        if (measure) {
            UsbCdc_NoteRingFree(client, currentFree, ringEpoch);   /* #1641: refused for space */
        }
        xSemaphoreGive(client->wMutex);
        return 0;
    }

    size_t bytesAdded = CircularBuf_AddBytes(&client->wCirbuf, (uint8_t*) data, len);
    if (measure) {
        UsbCdc_NoteRingFree(client, CircularBuf_NumBytesFree(&client->wCirbuf), ringEpoch);   /* #1641 */
    }
    xSemaphoreGive(client->wMutex);

#if PB_PROFILE_COUNTERS
    // #388: only count successful writes (bytesAdded > 0) — failed/empty
    // writes are short-circuit returns that don't represent encoder→buffer
    // copy work.
    if (bytesAdded > 0) {
        Streaming_AddProfileSample_WriteBuf(_CP0_GET_COUNT() - wbStart);
    }
#endif
    return bytesAdded;
}

size_t UsbCdc_WriteToBuffer(UsbCdcData_t* client, const char* data, size_t len) {
    return UsbCdc_AddToRing(client, data, len, false);
}

size_t UsbCdc_WriteStreamToBuffer(const char* data, size_t len) {
    return UsbCdc_AddToRing(&gRunTimeUsbSttings, data, len, true);
}

size_t UsbCdc_WriteToBufferUnless(const char* data, size_t len, bool (*refuse)(void)) {
    UsbCdcData_t* client = &gRunTimeUsbSttings;
    if ((len == 0) || (refuse == NULL)) return 0;
    if (xSemaphoreTake(client->wMutex, 0) != pdTRUE) {
        return 0;
    }
    size_t bytesAdded = 0;
    if (!refuse() && (CircularBuf_NumBytesFree(&client->wCirbuf) >= len)) {
        bytesAdded = CircularBuf_AddBytes(&client->wCirbuf, (uint8_t*) data, len);
    }
    xSemaphoreGive(client->wMutex);
    return bytesAdded;
}

/*
size_t UsbCdc_WriteDefault(const char* data, size_t len)
{
    return UsbCdc_Write(&g_BoardRuntimeConfig.usbSettings, data, len);
}*/

/**
 * Flushes data from the provided client
 * @param client The client to flush
 * @return  True if data is flushed, false otherwise
 */
static bool UsbCdc_Flush(UsbCdcData_t* client) {
    return UsbCdc_BeginWrite(client) &&
            UsbCdc_WaitForWrite(client);
}

bool UsbCdc_FlushWriteBuffer(void) {
    UsbCdcData_t* client = &gRunTimeUsbSttings;
    if (client->state != USB_CDC_STATE_PROCESS) {
        return false;
    }

    // Drain all data from the circular buffer within a total 500ms deadline.
    // Loops until the circular buffer is empty: wait for any in-flight DMA,
    // then start the next write chunk, repeat until nothing left to write.
    // All waits (both initial DMA and each new write DMA) share the deadline,
    // so the function is fully bounded even if the host disconnects mid-flush.
    // #525: already-latched host stall — don't burn the 500ms flush deadline
    // again. The latch clears in UsbCdc_FinalizeWrite (WRITE_COMPLETE ISR) once
    // the host resumes, independent of this call — no handle poll needed.
    if (client->writeStalled) {
        return false;
    }

    // #185: arm once for the whole flush, BEFORE the first handle check (see
    // UsbCdc_WriteWaitBegin). If a chunk's DMA finishes before its inner wait
    // is reached, its give is left for the next chunk's first take. That only
    // ends one 10 ms step early, and the handle re-check absorbs it.
    bool notified = UsbCdc_WriteWaitBegin();

    TickType_t start = xTaskGetTickCount();

    while (true) {
        // Wait for any in-flight DMA transfer to complete.
        while (client->writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
            if (UsbCdc_WaitSeesDtrEdge(client)) {   /* fw#1490 */
                return false;
            }
            if (client->state != USB_CDC_STATE_PROCESS) {
                return false;
            }
            if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(500)) {
                // #525: host stopped draining — bail without blocking/cancel.
                // The in-flight transfer completes when the host resumes; the
                // task stays responsive and the connection is preserved.
                if (!client->writeStalled) {   // #1234: time the latch from clear
                    gUsbWriteStalledSinceMs = (uint32_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
                }
                client->writeStalled = true;  // #525: latch — see field doc
                LOG_E_ONCE(LOG_ONCE_USB_FLUSH_STUCK,
                           "USB flush: host not reading - deferring");
                return false;
            }
            // #185: was vTaskDelay(pdMS_TO_TICKS(10)). Same cap, early wake.
            UsbCdc_WriteWaitStep(notified, pdMS_TO_TICKS(10));
        }

        // No in-flight DMA — start the next write chunk from the circular buffer.
        if (!UsbCdc_BeginWrite(client)) {
            return false;
        }

        // If no new DMA was started, the circular buffer is now empty — done.
        if (client->writeTransferHandle == USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
            return true;
        }
    }
}

static void UsbCdc_ReopenSwallowWrite(size_t len);

/**
 * Thin wrapper to match ScpiTransportWriteFn signature.
 */
static size_t UsbCdc_ScpiWrite(const char* data, size_t len) {
    /* #1385: a command still running after its opener left -- a compound
     * line's later units, once a USB SD:LISt? has been abandoned -- writes
     * into the void: consumed and counted, never queued, so
     * SCPI_WriteWithRetry neither retries it nor pumps it out to the next
     * opener. USB task only, the task every USB command runs on. */
    if (UsbCdc_CallerIsUsbTask() && UsbCdc_ReopenDropInCommand()) {
        UsbCdc_ReopenSwallowWrite(len);
        return len;
    }
    size_t n = UsbCdc_WriteToBuffer(NULL, data, len);
    if (n == 0 && len > 0) {
        // #572 drain-while-writing. WriteToBuffer returned 0 (the USB write
        // circular buffer is full, or its mutex is briefly busy). The buffer's
        // ONLY drainer is UsbCdc_BeginWrite, normally called from
        // UsbCdc_ProcessState — but SCPI commands are processed INLINE in the
        // USB task (ProcessState -> FinalizeRead -> SCPI_Input -> scpi_printf
        // -> here), so while a handler is emitting, ProcessState cannot run and
        // the buffer never drains. A large response (e.g. CONF:CAP:JSON? ~8KB)
        // into a streaming-shrunk (~2KB) USB buffer would then livelock
        // SCPI_WriteWithRetry until its retry budget expires, leaving the CDC
        // read un-armed = the "enumerated-but-CDC-dead" wedge. Pump the DMA
        // here so the circular buffer drains to the host before the caller's
        // (SCPI_WriteWithRetry) next retry, letting the already-chunked
        // response stream out in DMA-sized pieces. BeginWrite is a safe no-op
        // when a transfer is already in flight (it completes during the
        // retry's vTaskDelay) and is serialized on the same wMutex.
        UsbCdc_BeginWrite(&gRunTimeUsbSttings);
    }
    return n;
}

/**
 * Callback from libscpi: Implements the write operation
 * @param context The scpi context
 * @param data The data to write
 * @param len The length of 'data'
 * @return The number of characters written
 */
static size_t SCPI_USB_Write(scpi_t * context, const char* data, size_t len) {
    /* #1003/#1010: flush a compound-message ';' armed by libscpi
     * (SCPI_FlushPendingDelimiter, SCPIInterface.c) ahead of this unit's
     * own output, whether that output is about to arrive via
     * SCPI_ResultXxx() or straight through this call, as several
     * registered query callbacks (SYST:LOG?, ...) do. #1115: SYSTem:
     * STORage:SD:LISt? is NOT covered here -- its payload bypasses this
     * function entirely (sd_card_manager_DataReadyCB(), app_freertos.c,
     * writes straight into UsbCdc_WriteToBuffer()); SCPI_StorageSDListDir()
     * (SCPIStorageSD.c) calls SCPI_FlushPendingDelimiter() itself instead. */
    /* #1003/#1010 round 1, #1115 round 3: SCPI_TransportWrite() then
     * records whether the wire now ends in a line terminator, for the error
     * callback below. #1403: it also drops framing (terminator, lead, a bare
     * ';') while the USB stream runs and the message has no payload, so an
     * empty reply adds nothing to the stream. */
    return SCPI_TransportWrite(context, UsbCdc_ScpiWrite,
                               Streaming_BeginUsbFraming, data, len);
}

/**
 * Callback from libscpi: Implements the flush operation
 * @param context The scpi context
 * @return always SCPI_RES_OK
 */
static scpi_result_t SCPI_USB_Flush(scpi_t * context) {
    UNUSED(context);

    /* #1385 (audit r3): a reopen latched while this command ran means its
     * opener has gone, so whatever is queued for the reply is the previous
     * session's -- the recovery (UsbCdc_ServiceReopenEdge) drops it the
     * moment the command returns. Drop it here instead of sending it first:
     * the parser closes even an EMPTY successful query's line (processCommand
     * sets line_open for a query that wrote nothing, so writeNewLine sends a
     * CRLF), and no handler can suppress that -- this flush is where it
     * leaves. The drop is counted in UsbWriteDropBytes and, through the early
     * flag, once in UsbReopenAborts. The latch is cleared before the next
     * command is dispatched on every path (ServiceReopenEdge runs at the top
     * of each pass and immediately before FinalizeRead), so the new opener's
     * replies flush normally. Output written after the latch never reaches
     * the queue (UsbCdc_ScpiWrite swallows it) and nothing queued is armed
     * once the latch is set (UsbCdc_BeginWrite, and UsbCdc_Wrapper_Write's
     * check inside its critical section); a transfer armed before the edge
     * may still complete to the new opener, at most one dmaWriteBufferSize.
     * This check is kept
     * so the empty-query CRLF is dropped here, by name, rather than only by
     * those. USB task only, like the latch's other readers. */
    if (UsbCdc_ReopenDropInCommand()) {
        return SCPI_RES_OK;
    }

    if (UsbCdc_Flush(&gRunTimeUsbSttings)) {
        return SCPI_RES_OK;
    } else {
        return SCPI_RES_ERR;
    }
}

/**
 * Callback from libscpi: Implements the error operation
 * @param context The scpi context
 * @param err The scpi error code
 * @return always 0
 */
static int SCPI_USB_Error(scpi_t * context, int_fast16_t err) {
    char ip[100];
    // Don't print "No error" messages - err code 0 is used internally by SCPI lib
    if (err != 0) {
        const char *err_str = SCPI_ErrorTranslate(err);
        if (err_str == NULL) {
            err_str = "Unknown";
        }
        /* #1353: while the line could land inside a USB stream, write none.
         * The error is already on this transport's queue (libscpi queues
         * before it calls this), so SYSTem:ERRor? still reports it; only the
         * echo into the data stream is dropped, where it corrupted a frame
         * parser that has no text handling. Idle, the line is written exactly
         * as before: clients read it as the refusal of the command they just
         * sent. The check and the write are serialized against a START arming
         * (Streaming_BeginErrorEcho, streaming.c): when *counted* comes back
         * true, a START is refused BUSY until the exit below.
         * Logged once per session rather than per error, so a client retrying
         * a refused command cannot flood SYSTem:LOG?. */
        /* #1003/#1010: close an earlier unit's still-open value first, in
         * BOTH branches -- see SCPI_ErrorLineLead() (SCPIInterface.h). */
        const char *lead = SCPI_ErrorLineLead(context);
        bool counted = false;
        if (!Streaming_BeginUsbErrorEcho(&counted)) {
            /* #1403: framing -- closes an open payload line, and is dropped
             * when the message has no payload (SCPI_TransportWrite()). */
            if (lead[0] != '\0') {
                (void) SCPI_WriteFraming(context, lead, strlen(lead));
            }
            LOG_E_SESSION(LOG_SESSION_INBAND_ERROR_QUIET,
                          "SCPI Error %d: %.48s (not echoed: USB carries the stream)",
                          (int32_t) err, err_str);
            return 0;
        }
        snprintf(ip, sizeof(ip), "%s**ERROR: %d, \"%s\"\r\n", lead, (int32_t) err, err_str);
        size_t len = strlen(ip);
        size_t written = context->interface->write(context, ip, len);
        if (written != len) {
            // Write error occurred, but we can't do much about it in error handler
            // The error has been formatted, partial write is better than none
        }
        if (counted) {
            Streaming_ExitGatedCommand();
        }
        // Also log to our Logger so errors appear in SYST:LOG?
        LOG_E("SCPI Error %d: %s\r\n", (int32_t) err, err_str);
    }
    return 0;
}

/**
 * Callback from libscpi: Implements the control operation
 * @param context The scpi context
 * @param ctrl The control name
 * @param val The new value for the control
 * @return alwasy SCPI_RES_OK
 */
static scpi_result_t SCPI_USB_Control(scpi_t * context, scpi_ctrl_name_t ctrl, scpi_reg_val_t val) {
    UNUSED(context);
    UNUSED(val);
    if (SCPI_CTRL_SRQ == ctrl) {
        //fprintf(stderr, "**SRQ: 0x%X (%d)\r\n", val, val);
    } else {
        //fprintf(stderr, "**CTRL %02x: 0x%X (%d)\r\n", ctrl, val, val);
    }
    return SCPI_RES_OK;
}

static scpi_interface_t scpi_interface = {
    .write = SCPI_USB_Write,
    .error = SCPI_USB_Error,
    .reset = NULL,
    .control = SCPI_USB_Control,
    .flush = SCPI_USB_Flush,
};

/* #999: this transport's own SCPI parse buffer + error queue. Must NOT be
 * shared with wifi_tcp_server.c's -- see ScpiContextStorage in
 * SCPIInterface.h for why sharing corrupts both transports' commands and
 * errors. */
static ScpiContextStorage gUsbScpiStorage;

/**
 * Called to echo commands to the console
 * @param context The console theat made this call
 * @param textLen The length of the text to echo
 * @param text The text to echo
 */
static void microrl_echo(microrl_t* context, size_t textLen, const char* text) {
    UNUSED(context);
    UsbCdc_WriteToBuffer(&gRunTimeUsbSttings, text, textLen);
}

/**
 * Called to process a completed command
 * @param context The console theat made this call
 * @param commandLen The length of the command
 * @param command The command to process
 * @return The result of processing the command, or -1 if the command is invalid;
 */
static int microrl_commandComplete(microrl_t* context, size_t commandLen, const char* command) {
    UNUSED(context);

    if (command != NULL && commandLen > 0) {
        // Store command in history buffer
        size_t copyLen = (commandLen < SCPI_CMD_MAX_LENGTH - 1) ? commandLen : SCPI_CMD_MAX_LENGTH - 1;
        memcpy(gRunTimeUsbSttings.cmdHistory[gRunTimeUsbSttings.cmdHistoryHead], command, copyLen);
        gRunTimeUsbSttings.cmdHistory[gRunTimeUsbSttings.cmdHistoryHead][copyLen] = '\0';
        
        // Update circular buffer indices
        gRunTimeUsbSttings.cmdHistoryHead = (gRunTimeUsbSttings.cmdHistoryHead + 1) % SCPI_CMD_HISTORY_SIZE;
        if (gRunTimeUsbSttings.cmdHistoryCount < SCPI_CMD_HISTORY_SIZE) {
            gRunTimeUsbSttings.cmdHistoryCount++;
        }
        
        // Log the SCPI command received
        LOG_D("SCPI CMD: %.*s\r\n", commandLen, command);

        // #914: drain any deferred SD-task failure into THIS context before
        // dispatching the next command -- must run before SCPI_Input (see
        // SCPI_DrainDeferredSdError's own comment for why the ordering
        // matters).
        SCPI_DrainDeferredSdError(&gRunTimeUsbSttings.scpiContext);

        int result = SCPI_Input(
                &gRunTimeUsbSttings.scpiContext,
                command,
                commandLen);
        
        // Ensure any SCPI responses are flushed to the USB immediately
        // This prevents the desktop app from hanging when waiting for responses
        if (result > 0) {
            UsbCdc_BeginWrite(&gRunTimeUsbSttings);
        }
        
        return result;
    }

    SYS_DEBUG_MESSAGE(SYS_ERROR_ERROR, "NULL or zero length command.");
    return -1;
}

/**
 * fw#1265 round 4: the command line is over -- microrl has run the line's
 * execute callback and written the next prompt (microrl.c new_line_handler).
 * Releases a TAGGED SD:GET that armed as pending on this line, so its
 * `#SDGET` header cannot land before the prompt, inside the declared block.
 * Runs on the USB task, the task that wrote the prompt, so the prompt is
 * already in the write ring ahead of anything the SD task queues.
 */
static void microrl_lineDone(microrl_t* context) {
    UNUSED(context);
    SCPI_StorageSDGetLineEnd(&gRunTimeUsbSttings.scpiContext);
}

UsbCdcData_t* UsbCdc_GetSettings() {
    return &gRunTimeUsbSttings;
}

void UsbCdc_Initialize() {

    /* #185: this runs on app_USBDeviceTask (app_freertos.c), the task that
     * hosts UsbCdc_ProcessState and therefore every SCPI-over-USB flush.
     * Record it as the write-complete notification target (see
     * gUsbCdcTaskHandle). No write can be submitted before this returns. */
    gUsbCdcTaskHandle = xTaskGetCurrentTaskHandle();

    gRunTimeUsbSttings.state = USB_CDC_STATE_INIT;

    gRunTimeUsbSttings.deviceHandle = USB_DEVICE_HANDLE_INVALID;
    gRunTimeUsbSttings.isVbusDetected = false;
    gRunTimeUsbSttings.isConfigured = false;

    gRunTimeUsbSttings.deviceLineCodingData.dwDTERate = 9600;
    gRunTimeUsbSttings.deviceLineCodingData.bParityType = 0;
    gRunTimeUsbSttings.deviceLineCodingData.bParityType = 0;
    gRunTimeUsbSttings.deviceLineCodingData.bDataBits = 8;

    gRunTimeUsbSttings.readTransferHandle =
            USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    gRunTimeUsbSttings.writeTransferHandle =
            USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    gRunTimeUsbSttings.readBufferLength = 0;

    microrl_init(&gRunTimeUsbSttings.console, microrl_echo);
    microrl_set_echo(&gRunTimeUsbSttings.console, true);
    microrl_set_execute_callback(
            &gRunTimeUsbSttings.console,
            microrl_commandComplete);
    microrl_set_line_done_callback(
            &gRunTimeUsbSttings.console,
            microrl_lineDone);
    gRunTimeUsbSttings.scpiContext = CreateSCPIContext(&scpi_interface,
                                                       &gRunTimeUsbSttings,
                                                       &gUsbScpiStorage);

    // Allocate DMA write staging buffer from coherent pool (auto-sized at stream start)
    gRunTimeUsbSttings.dmaWriteBufferSize = USBCDC_DMA_WBUFFER_MAX;
    gRunTimeUsbSttings.dmaWriteBuffer = CoherentPool_Alloc("USB_write",
                                            gRunTimeUsbSttings.dmaWriteBufferSize);
    if (gRunTimeUsbSttings.dmaWriteBuffer == NULL) {
        LOG_E("[USB] Failed to allocate DMA write buffer from coherent pool");
    }

    // Initialize circular buffer from streaming buffer pool (partitioned at boot).
    // Re-partitioned at each stream start via UsbCdc_SetWriteBuffer.
    {
        uint8_t* buf; uint32_t len;
        StreamingBufferPool_GetUsb(&buf, &len);
        CircularBuf_InitExternal(&gRunTimeUsbSttings.wCirbuf,
            UsbCdc_Wrapper_Write, buf, len);
    }
    /* Create a mutex type semaphore. */
    gRunTimeUsbSttings.wMutex = xSemaphoreCreateMutex();

    if (gRunTimeUsbSttings.wMutex == NULL) {
        /* The semaphore was created successfully and
        can be used. */
    }

    //Release ownership of the mutex object
    xSemaphoreGive(gRunTimeUsbSttings.wMutex);
    
    // Initialize escape sequence state
    gRunTimeUsbSttings.escapeState = ESC_STATE_NONE;

}

void UsbCdc_PumpWrite(void) {
    /* Same guard order as the write branch of UsbCdc_ProcessState: only in
     * PROCESS state, and only when no transfer is already in flight (the
     * driver allows a single outstanding write). BeginWrite re-checks the
     * state itself; the check here keeps the intent readable at the call site.
     *
     * Safe to call from within a SCPI callback, but NOT because it is always
     * the same task -- it is not. SYST:STOR:SD:LISt? also serves TCP origin
     * (SCPIStorageSD.c) and is dispatched on app_WifiTask (pri 2) since #353,
     * so this can run concurrently with app_USBDeviceTask (pri 7) doing its own
     * ProcessState -> BeginWrite. Concurrent BeginWrite is tolerated because:
     *   - the consumer side runs under wMutex, the external serialization
     *     CircularBuffer.h requires for multiple consumers;
     *   - the DMA submit is claimed under the #127 writeInProgress flag inside
     *     a critical section, so the loser's callback returns -1 and
     *     CircularBuf_ProcessBytes consumes nothing on a negative return --
     *     no lost bytes, no double-consume;
     *   - -1 is not a USB_ERROR_* value (those are SCHAR_MIN-based), so it
     *     falls through BeginWrite's switch as "no action" and cannot trip the
     *     BEGIN_CLOSE arms.
     * Cross-task BeginWrite already exists on main (SYST:STR:STOP over TCP ->
     * UsbCdc_FlushWriteBuffer), so this adds an instance of a tolerated class,
     * not a new one. Do NOT weaken that locking on the belief that this is
     * single-task. Same-task re-entry is separately clean: over USB the SCPI
     * callback runs inside FinalizeRead, never with BeginWrite on the stack. */
    if (gRunTimeUsbSttings.state != USB_CDC_STATE_PROCESS) {
        return;
    }
    if (gRunTimeUsbSttings.writeTransferHandle !=
            USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
        return;                 /* a write is already in flight */
    }
    (void)UsbCdc_BeginWrite(&gRunTimeUsbSttings);
}

/* #1385: set when UsbCdc_ReopenAbandonInCommand or UsbCdc_ReopenDropInCommand
 * abandoned output for the latched edge, so the recovery that services that
 * edge counts it once even if nothing is left to drop by then. Written and cleared on the USB task
 * only (the in-command caller and the recovery), so no lock. */
static bool gUsbReopenAbandonedEarly = false;

/* #1385: account a USB SCPI write UsbCdc_ScpiWrite consumed because its
 * opener had gone. Remembered like an early drop, so the edge counts once in
 * UsbReopenAborts even when nothing was left queued. USB task only. */
static void UsbCdc_ReopenSwallowWrite(size_t len) {
    if (len == 0U) {
        return;
    }
    UsbCdc_CountWriteDrop((uint64_t)len);
    gUsbReopenAbandonedEarly = true;
}

/* The drop half of the reopen recovery: cancel the in-flight write and empty
 * the queue, and account the bytes. -> 1 if anything was dropped, 0 if
 * nothing was, -1 if wMutex could not be taken (nothing touched). */
static int UsbCdc_ReopenDropWrites(UsbCdcData_t* client) {
    bool dropped = false;
    uint32_t inFlight = 0U;
    uint32_t queued;
    if (xSemaphoreTake(client->wMutex, portMAX_DELAY) != pdTRUE) {
        return -1;
    }
    if (client->writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
        inFlight = client->writeBufferLength;   /* FinalizeWrite zeroes it */
        dropped = (UsbCdc_TxCancel() == DRV_USBHS_TX_CANCEL_DONE);
    }
    queued = CircularBuf_NumBytesAvailable(&client->wCirbuf);
    CircularBuf_Reset(&client->wCirbuf);
    xSemaphoreGive(client->wMutex);
    if (dropped || (queued > 0U)) {
        UsbCdc_CountWriteDrop((uint64_t)(dropped ? inFlight : 0U) + (uint64_t)queued);
        return 1;
    }
    return 0;
}

/* fw#1361 item 4: a new opener (DTR 0 -> 1). Abort a USB SD transfer still
 * running for the previous opener, drop that session's in-flight write and
 * the bytes queued behind it, so the new opener starts clean instead of
 * receiving the rest of a file it did not ask for (bench: ~1.9 MB on both
 * images). Everything pending at the edge is the previous session's: the
 * caller runs this before any command of the new session is dispatched
 * (UsbCdc_ServiceReopenEdge). The queue is emptied on every edge, including
 * when nothing is in flight -- a reply can sit queued, not yet submitted.
 * Order matters: the SD reply is marked abandoned BEFORE the queue is reset
 * under wMutex, and UsbCdc_WriteToBufferUnless checks that mark under the
 * same mutex, so an SD enqueue either lands before the reset or is refused.
 * The whole decision runs under wMutex: UsbCdc_BeginWrite (which another task
 * can run, via UsbCdc_FlushWriteBuffer) holds it from taking bytes off the
 * queue until USB_DEVICE_CDC_Write has published the handle, so a write
 * mid-submission is seen here as in flight, never as nothing. Lock order is
 * wMutex then the driver mutex, the same as BeginWrite's submit; nothing on
 * the abort's completion path takes wMutex (UsbCdc_FinalizeWrite does not).
 * The in-flight write is dropped whole and counted whole in
 * UsbWriteDropBytes, even if the host had ACKed part of it: the device cannot
 * tell how much (no byte accounting on this path), so the count is an upper
 * bound by at most one write. USB task only. */
static void UsbCdc_ReopenRecover(UsbCdcData_t* client) {
    bool aborted = sd_card_manager_AbortUsbReply();
    int dropped = UsbCdc_ReopenDropWrites(client);
    bool early = gUsbReopenAbandonedEarly;
    if (dropped < 0) {
        return;                 /* as before: nothing touched, nothing counted */
    }
    gUsbReopenAbandonedEarly = false;
    if (aborted || (dropped > 0) || early) {
        gUsbReopenAborts++;
    }
}

bool UsbCdc_ReopenAbandonInCommand(void) {
    /* The latch is a volatile bool written by the CDC event handler and
     * cleared only by UsbCdc_ServiceReopenEdge; an aligned bool read is
     * atomic, and a stale false only delays the caller by one poll. Same
     * order as UsbCdc_ReopenRecover: the SD reply is marked abandoned BEFORE
     * the queue is reset, so an SD enqueue either lands before the reset or
     * is refused (UsbCdc_WriteToBufferUnless). fw#1490: a DTR FALL counts
     * too -- the listing's opener has left, so it is abandoned at once, not
     * when a next opener raises DTR. */
    if (!gRunTimeUsbSttings.dtrOpenEdge && !gRunTimeUsbSttings.dtrFell) {
        return false;
    }
    bool aborted = sd_card_manager_AbortUsbReply();
    int dropped = UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings);
    if (aborted || (dropped > 0)) {
        gUsbReopenAbandonedEarly = true;
    }
    return true;
}

/* #1385 (r8): the transport's half of UsbCdc_ReopenAbandonInCommand -- the
 * latch check and the drop, WITHOUT marking the SD reply abandoned. The USB
 * write paths (UsbCdc_BeginWrite, UsbCdc_ScpiWrite, SCPI_USB_Flush) call this,
 * and every reply's write goes through them, so they must not reach
 * sd_card_manager_* (#1353: a command allowed mid-stream may not, SPI4 being
 * shared with the WINC; tools/lint/scpi_stream_gate.py). The SD-module callers
 * -- the pumped SD:LISt? wait and SCPI_StorageSDListDir's re-check -- keep
 * UsbCdc_ReopenAbandonInCommand, which also stops the SD reply at once.
 *
 * Ordering. The rule the recovery keeps is: the SD reply is marked abandoned
 * BEFORE the queue is reset, and UsbCdc_WriteToBufferUnless checks that mark
 * under the same wMutex (UsbCdc_ReopenRecover, UsbCdc_ReopenAbandonInCommand),
 * so an SD chunk either lands before the reset and is dropped with it, or is
 * refused. This drop resets the queue with no mark, so an SD chunk can land
 * after it -- and nothing lets it out: no transfer is armed while the latch is
 * set (UsbCdc_Wrapper_Write refuses inside its critical section, and
 * UsbCdc_BeginWrite drops or leaves the queue), and the latch is cleared only
 * by UsbCdc_ServiceReopenEdge, whose UsbCdc_ReopenRecover marks the SD reply
 * and THEN resets the queue, dropping and counting that chunk. A still-running
 * SD reply is counted there too (sd_card_manager_AbortUsbReply sees it). USB
 * task only. -> true if the latch is set. */
static bool UsbCdc_ReopenDropInCommand(void) {
    if (!gRunTimeUsbSttings.dtrOpenEdge) {
        return false;
    }
    if (UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings) > 0) {
        gUsbReopenAbandonedEarly = true;
    }
    return true;
}

/* fw#1490: a USB-task write wait's per-step check for a DTR edge (either
 * direction), latched by the CDC event handler, which also wakes the wait.
 * -> true when an edge is latched: the wait must stop waiting for a transfer
 * that belongs to an opener that has gone. On the USB task the in-flight
 * write is cancelled and the queue dropped AT ONCE (UsbCdc_ReopenDropWrites),
 * instead of after the command returns, so an armed transfer cannot complete
 * to the next opener while the wait sleeps (#1472's residual: the final
 * SCPI_USB_Flush). These are the waits that step through
 * UsbCdc_WriteWaitStep, which the edge's notification wakes. A pumped
 * SD:LISt? is NOT one of them: it blocks on the SD completion semaphore in
 * 2 ms slices (sd_card_manager_WaitForCompletionPumped), which the
 * notification does not wake, so it sees the edge through
 * UsbCdc_ReopenAbandonInCommand at its next slice -- up to one slice after
 * the edge, not at it (open: #1509). The transport's drop only: these waits
 * sit on the USB write path, which must not reach sd_card_manager_* (#1353).
 * The drop is remembered so the edge's open counts it once in
 * UsbReopenAborts. The latches are left for UsbCdc_ServiceReopenEdge, which
 * runs between commands. Another task (the TCP STOP flush) only stops
 * waiting; the drop is the USB task's. */
static bool UsbCdc_WaitSeesDtrEdge(UsbCdcData_t* client) {
    if (!client->dtrOpenEdge && !client->dtrFell) {
        return false;
    }
    if (UsbCdc_CallerIsUsbTask() && (UsbCdc_ReopenDropWrites(client) > 0)) {
        gUsbReopenAbandonedEarly = true;
    }
    return true;
}

/* fw#1361 item 4: act on a latched DTR 0 -> 1 edge. Called at the top of each
 * pass, immediately before a received command is dispatched, and immediately
 * after the dispatch returns -- never INSIDE a command. Before dispatch: the
 * host's open sets DTR (a control request it waits on) before it writes, so an
 * edge belonging to the new opener is latched by the time its first command
 * has been read; checking only at the top of the pass let a command read in
 * the same pass run first, and the next pass then cancelled that command's own
 * reply as the previous session's. After dispatch: an edge latched while the
 * previous opener's command ran is acted on before this task submits the next
 * read or write, so a reply that command armed (an SD:GET, possibly the last
 * of a compound line) is aborted, and its queued and in-flight bytes are
 * dropped, before this task sends any of it. It is
 * deliberately not acted on inside a command: a handler that is still running
 * (a pumped SD:LISt?, or a GET before it arms) would carry on after the
 * recovery. A USB SD:LISt? still running at the reopen used to keep sending
 * its listing until its handler returned; since #1385 its pumped wait checks
 * this latch (UsbCdc_ReopenAbandonInCommand), abandons the listing and drops
 * the previous opener's queued and in-flight bytes at once, and stops
 * pumping, and the recovery below still runs when the handler returns. The
 * USB SCPI flush (SCPI_USB_Flush), the SCPI write (UsbCdc_ScpiWrite), the
 * submit (UsbCdc_BeginWrite) and the arm (UsbCdc_Wrapper_Write, inside its
 * critical section) check the same latch, so nothing a command whose opener
 * left writes or queued is armed once the latch is set. A transfer armed
 * before the edge may complete to the new opener: at most one
 * dmaWriteBufferSize, and not zero, because a host can read an armed
 * transfer before it raises DTR. */
static void UsbCdc_ServiceReopenEdge(UsbCdcData_t* client) {
    /* fw#1490: a DTR FALL first -- the opener left. The same abort and drop
     * as the recovery, but not counted here: UsbReopenAborts counts OPENS
     * (the wiki row), so the drop is remembered and the next open's recovery
     * counts it once. A fall and a rise latched in one pass are serviced in
     * that order, as they happened. The drop runs whatever the abort
     * returned, as in the two siblings: aborting the SD reply only marks its
     * producer, it cancels no USB transfer, so `aborted || drop()` would leave
     * the armed transfer and the queue for the next opener (fw#1503 r1). */
    if (client->dtrFell) {
        client->dtrFell = false;
        bool aborted = sd_card_manager_AbortUsbReply();
        int dropped = UsbCdc_ReopenDropWrites(client);
        if (aborted || (dropped > 0)) {
            gUsbReopenAbandonedEarly = true;
        }
    }
    if (client->dtrOpenEdge) {
        client->dtrOpenEdge = false;
        UsbCdc_ReopenRecover(client);
    }
}

/* fw#1361: a fresh enumeration. Drop a command the old enumeration received
 * but nobody processed, and the backlog queued while no host was reading,
 * which would otherwise be dumped into the next session that asserts DTR. A
 * buffered command is dropped only if its epoch stamp predates the latest
 * CONFIGURED: one the NEW enumeration sent is kept, however the task's pass
 * interleaves with the event (a CONFIGURED can land while a long command runs,
 * and the task may then submit and complete the new enumeration's first read
 * before it gets here). The stamp and the epoch are read together with the USB
 * interrupt masked. Serviced at the top of each pass and immediately before a
 * received command is dispatched. */
static void UsbCdc_ServiceSessionReset(UsbCdcData_t* client) {
    if (client->sessionReset) {
        client->sessionReset = false;
        taskENTER_CRITICAL();
        if (client->readEpoch != client->sessionEpoch) {
            client->readBufferLength = 0;
        }
        taskEXIT_CRITICAL();
        if (xSemaphoreTake(client->wMutex, portMAX_DELAY) == pdTRUE) {
            CircularBuf_Reset(&client->wCirbuf);
            xSemaphoreGive(client->wMutex);
        }
    }
}

void UsbCdc_ProcessState() {

    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);   /* fw#1361 item 4 */
    UsbCdc_ServiceSessionReset(&gRunTimeUsbSttings);

    switch (gRunTimeUsbSttings.state) {
        case USB_CDC_STATE_INIT:
            //GPIO_WritePin(g_boardState.led2Id, false);

            /* Open the device layer */
            gRunTimeUsbSttings.deviceHandle = USB_DEVICE_Open(USB_DEVICE_INDEX_0, DRV_IO_INTENT_READWRITE);

            if (gRunTimeUsbSttings.deviceHandle != USB_DEVICE_HANDLE_INVALID) {
                /* Register a callback with device layer to get event notification (for end point 0) */
                USB_DEVICE_EventHandlerSet(
                        gRunTimeUsbSttings.deviceHandle,
                        UsbCdc_EventHandler,
                        0);

                gRunTimeUsbSttings.state = USB_CDC_STATE_WAIT;
            } else {
                /* The Device Layer is not ready to be opened. We should try
                 * again later. */
            }

            break;
        case USB_CDC_STATE_PROCESS:
            // If a write operation is not in progress
            if (gRunTimeUsbSttings.readTransferHandle ==
                    USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
                // Process any input. #1279: deferred (not dropped) while an idle
                // SD-buffer restore on the TCP task holds the command gate; the
                // bytes stay in readBuffer and the host is NAKed until it lowers.
                if (ScpiCmdGate_TryEnter(SCPI_CMD_GATE_USB)) {
                    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);   /* fw#1361 */
                    UsbCdc_ServiceSessionReset(&gRunTimeUsbSttings);
                    UsbCdc_FinalizeRead(&gRunTimeUsbSttings);
                    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);   /* fw#1361 */
                    ScpiCmdGate_Exit(SCPI_CMD_GATE_USB);
                }

                // Schedule the next read
                if (!UsbCdc_BeginRead(&gRunTimeUsbSttings)) {
                    break;
                }
            }

            // I a read operation is not in progress
            if (gRunTimeUsbSttings.writeTransferHandle ==
                    USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
                // Schedule any output;
                if (!UsbCdc_BeginWrite(&gRunTimeUsbSttings)) {
                    break;
                }

            }
#if PB_PROFILE_COUNTERS
            else {
                // #388: state-machine iteration where the prior DMA
                // transfer hadn't completed — count these to size how
                // often the single-in-flight-DMA pattern stalls progress.
                Streaming_AddProfileSample_DmaIdle();
            }
#endif

            break;
        case USB_CDC_STATE_BEGIN_CLOSE:
            //GPIO_WritePin(g_boardState.led2Id, false);

            if (gRunTimeUsbSttings.deviceHandle != USB_DEVICE_HANDLE_INVALID) {
                USB_DEVICE_Close(gRunTimeUsbSttings.deviceHandle);
                gRunTimeUsbSttings.deviceHandle = USB_DEVICE_HANDLE_INVALID;

                gRunTimeUsbSttings.state = USB_CDC_STATE_WAIT;
            }

            gRunTimeUsbSttings.state = USB_CDC_STATE_CLOSED;

            break;
        case USB_CDC_STATE_CLOSED:
            //GPIO_WritePin(g_boardState.led2Id, false);

            gRunTimeUsbSttings.deviceHandle = USB_DEVICE_HANDLE_INVALID;

            gRunTimeUsbSttings.readTransferHandle =
                    USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
            gRunTimeUsbSttings.writeTransferHandle =
                    USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
            gRunTimeUsbSttings.readBufferLength = 0;
            /* #127/#617: teardown funnel. The endpoint-halt / terminated-by-
             * host resets in BeginRead/BeginWrite reach CLOSED only through
             * BEGIN_CLOSE - no event handler clears them - so release the
             * write claim here too. An in-flight write abandoned at teardown
             * must not leave writeInProgress stuck true and wedge every write
             * after re-enumeration. */
            gRunTimeUsbSttings.writeInProgress = false;

            gRunTimeUsbSttings.state = USB_CDC_STATE_INIT;

            break;
        case USB_CDC_STATE_WAIT: // No action
        default:
            break;
    }

    gUsbTaskPasses++;   /* #1449: a finished pass; every state breaks to here */
}

bool UsbCdc_IsActive() {
    return (gRunTimeUsbSttings.state == USB_CDC_STATE_PROCESS);
}

void UsbCdc_SetTransparentMode(bool value) {
    gRunTimeUsbSttings.isTransparentModeActive = value;
}

bool UsbCdc_IsVbusDetected(void) {
    return gRunTimeUsbSttings.isVbusDetected;
}

bool UsbCdc_IsConfigured(void) {
    return gRunTimeUsbSttings.isConfigured;
}

void UsbCdc_GetBusEventSnapshot(UsbCdcBusEventSnapshot_t* out) {
    if (out == NULL) {
        return;
    }
    /* Task context (the SCPI STATS callback): one critical section, so the
     * counters and the state are read as one consistent set. */
    taskENTER_CRITICAL();
    out->suspendEvents = gUsbSuspendEvents;
    out->resumeEvents = gUsbResumeEvents;
    out->resetEvents = gUsbResetEvents;
    out->configuredEvents = gUsbConfiguredEvents;
    out->deconfiguredEvents = gUsbDeconfiguredEvents;
    out->cdcState = (uint32_t)gRunTimeUsbSttings.state;
    out->configured = gRunTimeUsbSttings.isConfigured;
    taskEXIT_CRITICAL();
}

void UsbCdc_GetRxSnapshot(UsbCdcRxSnapshot_t* out) {
    if (out == NULL) {
        return;
    }
    DRV_USBHS_RX_STATE rx = {0};
    /* One critical section: it masks both USB interrupts and stops the USB
     * task, so the CDC view and the driver's view are of the same moment. */
    taskENTER_CRITICAL();
    out->taskPasses = gUsbTaskPasses;
    out->readArmed = (gRunTimeUsbSttings.readTransferHandle !=
            USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID);
    out->readPendingBytes = (uint32_t)gRunTimeUsbSttings.readBufferLength;
    out->readSubmitFails = gUsbReadSubmitFails;
    out->readLastResult = gUsbReadLastResult;
    out->readsCompleted = gUsbReadsCompleted;
    out->rxDmaErrors = gDrvUsbhsRxDmaErrorCount;
    out->txDmaErrors = gDrvUsbhsTxDmaErrorCount;
    (void) DRV_USBHS_DEVICE_EndpointRxStateGet(USBCDC_BULK_OUT_EP, &rx);
    taskEXIT_CRITICAL();
    out->irpQueued = rx.irpQueued;
    out->packetReady = rx.packetReady;
    out->rxDmaInUseMask = rx.dmaInUseMask;
    out->rxDmaEnabledMask = rx.dmaEnabledMask;
    out->rxDmaRemaining = rx.dmaRemaining;
}

tRunTimeUsbSettings* UsbCdc_GetRuntimeSettings(void) {
    // Return pointer to runtime settings for monitoring USB state
    return (tRunTimeUsbSettings*)&gRunTimeUsbSttings;
}

bool UsbCdc_ResizeWriteBuffer(uint32_t newSize) {
    if (newSize < USBCDC_WBUFFER_SIZE) newSize = USBCDC_WBUFFER_SIZE;
    if (gRunTimeUsbSttings.wCirbuf.buf_size == newSize) return true;

    // Wait for any in-flight USB DMA write to complete.
    TickType_t start = xTaskGetTickCount();
    while (gRunTimeUsbSttings.writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(1000)) {
            LOG_E("USB resize aborted: write transfer stuck");
            return false;
        }
        vTaskDelay(1);
    }

    // Use streaming buffer pool — re-partition handles the memory.
    // This is a no-op on the USB side; the actual swap happens in
    // UsbCdc_SetWriteBuffer which is called after pool partition.
    return true;
}

void UsbCdc_SetWriteBuffer(uint8_t* buf, uint32_t size) {
    if (buf == NULL || size == 0) return;

    xSemaphoreTake(gRunTimeUsbSttings.wMutex, portMAX_DELAY);

    uint32_t oldSize = gRunTimeUsbSttings.wCirbuf.buf_size;
    gRunTimeUsbSttings.wCirbuf.buf_ptr = buf;
    gRunTimeUsbSttings.wCirbuf.buf_size = size;
    gRunTimeUsbSttings.wCirbuf.insertPtr = buf;
    gRunTimeUsbSttings.wCirbuf.removePtr = buf;
    gRunTimeUsbSttings.wCirbuf.producedBytes = 0;
    gRunTimeUsbSttings.wCirbuf.consumedBytes = 0;
    gRunTimeUsbSttings.wCirbuf._ownsMemory = false;  // Pool-managed

    xSemaphoreGive(gRunTimeUsbSttings.wMutex);

    LOG_I("USB circular buffer: %u -> %u bytes", (unsigned)oldSize, (unsigned)size);
}


/* #1279: bytes queued in the write circular buffer that UsbCdc_SetWriteBuffer
 * would discard. Read under wMutex, the lock every producer and the consumer
 * hold, so the count is never torn against an AddBytes/ProcessBytes.
 *
 * 0 outside PROCESS: an unconfigured or closed CDC has no host to deliver to,
 * and counting there would make an idle re-partition wait on bytes nobody can
 * ever drain. */
uint32_t UsbCdc_PendingWriteBytes(void) {
    if (gRunTimeUsbSttings.state != USB_CDC_STATE_PROCESS) {
        return 0u;
    }
    xSemaphoreTake(gRunTimeUsbSttings.wMutex, portMAX_DELAY);
    uint32_t n = CircularBuf_NumBytesAvailable(&gRunTimeUsbSttings.wCirbuf);
    xSemaphoreGive(gRunTimeUsbSttings.wMutex);
    return n;
}

/* #1279: is the caller app_USBDeviceTask, the USB SCPI task? */
bool UsbCdc_CallerIsUsbTask(void) {
    return (gUsbCdcTaskHandle != NULL) &&
           (xTaskGetCurrentTaskHandle() == gUsbCdcTaskHandle);
}

/* #1279 r4: the USB side of the coherent-DMA swap. SCPI_SwapCoherentDmaBuffers
 * calls these ONLY with the scheduler suspended, so nothing here may block,
 * yield or log; the mutex take is the zero-wait kind, which FreeRTOS allows
 * suspended (the blocking-with-ticks form is what it asserts against).
 *
 * WHAT MAKES THE USB DMA STAGING REGION "IDLE", and why each term is needed:
 *  - writeInProgress / writeTransferHandle: UsbCdc_Wrapper_Write claims
 *    writeInProgress under a critical section BEFORE it copies into
 *    dmaWriteBuffer and submits, and UsbCdc_FinalizeWrite (WRITE_COMPLETE ISR)
 *    releases it, so the pair covers copy, submit and transfer. The only call
 *    to USB_DEVICE_CDC_Write is in that function, reached only through
 *    CircularBuf_ProcessBytes from UsbCdc_BeginWrite, in task context; the ISR
 *    paths only clear or flip state, they never submit. So with the scheduler
 *    suspended and these clear, nothing can start a transfer from the old
 *    region until resume.
 *  - wMutex taken (zero wait): UsbCdc_BeginWrite holds it across
 *    ProcessBytes -> Wrapper_Write. A task preempted there has read
 *    dmaWriteBufferSize as its length cap but not yet claimed writeInProgress;
 *    committing a SMALLER buffer under it would let the copy overflow. Holding
 *    the mutex proves no such task exists.
 *  - queued ring bytes: a WAIT (DTR low) ring is not drained, but DTR going
 *    high flips the state straight to PROCESS and the USB task then delivers
 *    it (the r4 finding). So an idle restore that must keep queued output
 *    (keepDeliverable) is refused while a PROCESS ring holds bytes -- the
 *    caller retries until it drains -- and bytes that can NOT be delivered now
 *    (non-PROCESS) are discarded at commit, atomically with the swap, so
 *    nothing is torn between the check and the reset. */
static bool gUsbSwapDiscardRing;

bool UsbCdc_DmaSwapAcquire(bool keepDeliverable, uint32_t *discardBytes) {
    *discardBytes = 0u;
    if (xSemaphoreTake(gRunTimeUsbSttings.wMutex, 0) != pdTRUE) {
        return false;
    }
    uint32_t q = CircularBuf_NumBytesAvailable(&gRunTimeUsbSttings.wCirbuf);
    bool deliverable = (gRunTimeUsbSttings.state == USB_CDC_STATE_PROCESS);
    if (gRunTimeUsbSttings.writeInProgress ||
        gRunTimeUsbSttings.writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID ||
        (keepDeliverable && deliverable && q != 0u)) {
        xSemaphoreGive(gRunTimeUsbSttings.wMutex);
        return false;
    }
    gUsbSwapDiscardRing = keepDeliverable && q != 0u;
    *discardBytes = gUsbSwapDiscardRing ? q : 0u;
    return true;                       /* wMutex stays held until Commit/Release */
}

void UsbCdc_DmaSwapCommitAndRelease(uint8_t* buf, uint32_t size) {
    if (gUsbSwapDiscardRing) {
        CircularBuf_Reset(&gRunTimeUsbSttings.wCirbuf);
    }
    gRunTimeUsbSttings.dmaWriteBuffer = buf;
    gRunTimeUsbSttings.dmaWriteBufferSize = size;
    gUsbSwapDiscardRing = false;
    xSemaphoreGive(gRunTimeUsbSttings.wMutex);
}

void UsbCdc_DmaSwapRelease(void) {
    gUsbSwapDiscardRing = false;
    xSemaphoreGive(gRunTimeUsbSttings.wMutex);
}