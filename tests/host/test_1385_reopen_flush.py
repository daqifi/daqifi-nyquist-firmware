#!/usr/bin/env python3
"""#1385: nothing a departed opener's command writes or queued is ARMED once
the reopen is latched, and the next session's replies flow normally.

What this cannot show, by design: a transfer armed BEFORE the edge may still
complete to the next opener -- at most one dmaWriteBufferSize of the previous
opener's output. It cannot be zero: a host can read an armed transfer before it
raises DTR, the only reopen signal the device sees. The model's transfers
complete at once except in row 11, so "A's bytes" below means bytes SENT after
the edge.

Extracts the REAL functions from firmware/src/services/UsbCdc/UsbCdc.c --
UsbCdc_CountWriteDrop, the early-abandon flag, UsbCdc_ReopenSwallowWrite,
UsbCdc_ReopenDropWrites, UsbCdc_ReopenRecover, UsbCdc_ReopenAbandonInCommand,
UsbCdc_ReopenDropInCommand, UsbCdc_ServiceReopenEdge, UsbCdc_Wrapper_Write,
UsbCdc_BeginWrite, UsbCdc_ScpiWrite, UsbCdc_WriteToBufferUnless and
SCPI_USB_Flush -- into one translation unit with host
stand-ins for the write queue (a small byte ring, drained through the real
wrapper like the firmware's CircularBuf callback), the driver write (it arms a
transfer; by default the transfer completes at once onto the wire, in row 11 it
stays armed), the mutex, the driver cancel, the
SD reply abort and the task identity. Nothing here is copied from the firmware
by hand, so an edit to any of those functions is what gets tested.

Rows (audit r3 -- the flush):
  1. latch set, a 2-byte line ending queued (the empty query's CRLF): the
     flush returns OK, does NOT reach UsbCdc_Flush, the queue is empty and
     UsbWriteDropBytes grew by 2;
  2. the edge is then serviced: the latch is clear and UsbReopenAborts grew
     by exactly 1 (the early drop is counted once, even with nothing left);
  3. the next command's reply (5 bytes) is flushed normally: UsbCdc_Flush is
     reached, the 5 bytes go out, the drop count is unchanged;
  4. no latch at all: a flush is a plain flush and counts nothing;
  5. latch set with nothing queued: the flush still does not flush, drops
     nothing, and servicing the edge does not count an abort.
Rows (audit r4 -- the #572 write pump, #1488 site (d)):
  6. a compound line with output both BEFORE and AFTER the reopen edge, the
     ring smaller than either unit's output: what A wrote before the edge
     reaches the wire (A was still there), what it wrote after is swallowed,
     what was still queued at the edge is dropped, and after the edge the
     wire carries B's reply and nothing else -- none of A's bytes is sent
     after the edge;
  7. a latched write on the USB task returns len, queues nothing, submits
     nothing and counts len;
  8. bytes queued at the edge and NO later write (the submit after
     SCPI_Input is the next thing to run): nothing is submitted, they are
     dropped and counted;
  9. the same from ANOTHER task (UsbCdc_PumpWrite on the WiFi task): nothing
     is submitted, the bytes stay queued, and the USB task's edge service
     drops and counts them.
 10. liveness: B opens and sends NOTHING (a client that only listens). One
     idle pass of the USB task -- the real statements UsbCdc_ProcessState
     runs before its state switch, which the task loop runs every tick --
     clears the latch; what another task queued while it was set is dropped
     as the previous session's, and output queued after it reaches B.
Row (audit r5 -- the arm):
 11. transfers that do NOT complete at once, and the edge lands after
     BeginWrite's check, while it waits for wMutex: UsbCdc_Wrapper_Write's
     check inside its critical section refuses to arm, takes nothing from
     the queue and leaves the handle invalid; the edge service then drops
     and counts A's bytes, and B's next output is armed.

--mutants applies source mutations to the extracted firmware and requires
each to fail a row (control first: the unmutated source must pass).
Rows (r8 -- the transport no longer calls into sd_card_manager, #1353):
 12. ORDER, the recovery: an SD chunk offered the instant the recovery gives
     wMutex back (after its queue reset) is refused, because the SD reply was
     marked abandoned BEFORE the reset; the edge is counted once;
 13. ORDER, UsbCdc_ReopenAbandonInCommand (the pumped SD:LISt? path): the same;
     and the edge is still counted once when the SD reply has ended before
     the recovery runs (the early mark carries it);
 14. the transport's in-command drop (UsbCdc_ScpiWrite) does NOT touch the SD
     reply; an SD chunk queued after that drop is never armed while the latch
     is set, and the recovery drops and counts it -- after the edge the wire
     carries B's reply and nothing of the SD reply.
"""

import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1399_list_timeout_framing import function_body  # noqa: E402

USB = os.path.join(HERE, "../../firmware/src/services/UsbCdc/UsbCdc.c")

# In translation-unit order: each is defined before its first caller.
SIGS = [
    ("static void UsbCdc_CountWriteDrop(uint64_t n)",
     r"^static\s+void\s+UsbCdc_CountWriteDrop\s*\([^)]*\)\s*"),
    (None, None),          # the early-abandon flag goes here
    ("static void UsbCdc_ReopenSwallowWrite(size_t len)",
     r"^static\s+void\s+UsbCdc_ReopenSwallowWrite\s*\([^)]*\)\s*(?=\{)"),
    ("static int UsbCdc_ReopenDropWrites(UsbCdcData_t* client)",
     r"^static\s+int\s+UsbCdc_ReopenDropWrites\s*\([^)]*\)\s*"),
    ("static void UsbCdc_ReopenRecover(UsbCdcData_t* client)",
     r"^static\s+void\s+UsbCdc_ReopenRecover\s*\([^)]*\)\s*"),
    ("bool UsbCdc_ReopenAbandonInCommand(void)",
     r"^bool\s+UsbCdc_ReopenAbandonInCommand\s*\(\s*void\s*\)\s*"),
    ("static bool UsbCdc_ReopenDropInCommand(void)",
     r"^static\s+bool\s+UsbCdc_ReopenDropInCommand\s*\(\s*void\s*\)\s*(?=\{)"),
    ("static void UsbCdc_ServiceReopenEdge(UsbCdcData_t* client)",
     r"^static\s+void\s+UsbCdc_ServiceReopenEdge\s*\([^)]*\)\s*"),
    ("int UsbCdc_Wrapper_Write(uint8_t* buf, uint32_t len)",
     r"^int\s+UsbCdc_Wrapper_Write\s*\([^)]*\)\s*(?=\{)"),
    ("static bool UsbCdc_BeginWrite(UsbCdcData_t* client)",
     r"^static\s+bool\s+UsbCdc_BeginWrite\s*\([^)]*\)\s*(?=\{)"),
    ("static size_t UsbCdc_ScpiWrite(const char* data, size_t len)",
     r"^static\s+size_t\s+UsbCdc_ScpiWrite\s*\([^)]*\)\s*(?=\{)"),
    ("size_t UsbCdc_WriteToBufferUnless(const char* data, size_t len, bool (*refuse)(void))",
     r"^size_t\s+UsbCdc_WriteToBufferUnless\s*\(.*\)\s*(?=\{)"),
    ("static scpi_result_t SCPI_USB_Flush(scpi_t * context)",
     r"^static\s+scpi_result_t\s+SCPI_USB_Flush\s*\([^)]*\)\s*"),
]

PRELUDE = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int scpi_t;
typedef int scpi_result_t;
#define SCPI_RES_OK 1
#define SCPI_RES_ERR (-1)
#define UNUSED(x) ((void)(x))
#define pdTRUE 1
#define portMAX_DELAY 0xFFFFFFFFu
#define PB_PROFILE_COUNTERS 0
static int gCritDepth;
#define taskENTER_CRITICAL() (gCritDepth++)
#define taskEXIT_CRITICAL() (gCritDepth--)
#define LOG_D(...) ((void)0)
#define SYS_DEBUG_MESSAGE(...) ((void)0)
#define LOG_E(...) ((void)0)
#define USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID (-1)
#define USB_DEVICE_CDC_INDEX_0 0
#define USB_DEVICE_CDC_TRANSFER_FLAGS_DATA_COMPLETE 1
#define DRV_USBHS_TX_CANCEL_DONE 1
typedef int USB_DEVICE_CDC_RESULT;
enum { USB_DEVICE_CDC_RESULT_OK = 0,
       USB_DEVICE_CDC_RESULT_ERROR_INSTANCE_NOT_CONFIGURED = -100,
       USB_DEVICE_CDC_RESULT_ERROR_INSTANCE_INVALID,
       USB_DEVICE_CDC_RESULT_ERROR_PARAMETER_INVALID,
       USB_DEVICE_CDC_RESULT_ERROR_ENDPOINT_HALTED,
       USB_DEVICE_CDC_RESULT_ERROR_TERMINATED_BY_HOST,
       USB_DEVICE_CDC_RESULT_ERROR_TRANSFER_SIZE_INVALID,
       USB_DEVICE_CDC_RESULT_ERROR_TRANSFER_QUEUE_FULL,
       USB_DEVICE_CDC_RESULT_ERROR };
enum { USB_CDC_STATE_PROCESS = 1, USB_CDC_STATE_BEGIN_CLOSE = 2 };
#define RING_CAP 8u
typedef struct { uint8_t b[RING_CAP]; uint32_t n; } CircularBuf_t;
typedef struct {
    int state;
    int wMutex;
    int writeTransferHandle;
    uint32_t writeBufferLength;
    uint32_t dmaWriteBufferSize;
    CircularBuf_t wCirbuf;
    volatile bool dtrOpenEdge;
    volatile bool dtrFell;             /* fw#1490 */
    volatile bool writeInProgress;
    uint8_t dmaWriteBuffer[64];
    int scpiContext;                   /* #1689: only its address is taken */
} UsbCdcData_t;
/* #1689: the reopen edge drops a pending cut-line terminator. That is SCPI
 * state, outside this model; the Makefile pins the call itself. */
static void SCPI_ForgetCutLine(int *context) { (void)context; }
static UsbCdcData_t gRunTimeUsbSttings;
static volatile uint64_t gUsbWriteDropBytes;
static volatile uint32_t gUsbReopenAborts;
static int gFlushCalls, gMutexHeld, gOnUsbTask = 1;
static int gHold;                /* row 11: an armed transfer stays armed */
static int gArms;                /* transfers the driver was asked to arm */
static int gEdgeOnTake;          /* row 11: the edge lands while BeginWrite waits */
static char gWire[256];          /* everything BeginWrite handed the host */
static size_t gWireLen;
static int xSemaphoreTake(int m, uint32_t t) {
    (void)m; (void)t; gMutexHeld++;
    if (gEdgeOnTake) { gEdgeOnTake = 0; gRunTimeUsbSttings.dtrOpenEdge = true; }
    return pdTRUE;
}
size_t UsbCdc_WriteToBufferUnless(const char* data, size_t len, bool (*refuse)(void));
/* The SD reply (r8): gSdActive = a USB SD reply is running; gSdMarked = it has
 * been marked abandoned (sd_card_manager's gUsbReplyAbandoned), which is what
 * the SD side's enqueue predicate reads under wMutex. */
static int gSdActive, gSdMarked, gAbortCalls;
static bool sd_reply_abandoned(void) { return gSdMarked != 0; }
/* Rows 12/13: offer one SD chunk the instant the next wMutex is given back. */
static int gSdOnGive;
static size_t gSdLanded;
static void xSemaphoreGive(int m) {
    (void)m; gMutexHeld--;
    if (gSdOnGive) { gSdOnGive = 0; gSdLanded = UsbCdc_WriteToBufferUnless("SD", 2, sd_reply_abandoned); }
}
static uint32_t CircularBuf_NumBytesFree(CircularBuf_t *b) { return RING_CAP - b->n; }
static size_t CircularBuf_AddBytes(CircularBuf_t *b, uint8_t *d, size_t len) {
    memcpy(b->b + b->n, d, len); b->n += (uint32_t)len; return len;
}
static uint32_t CircularBuf_NumBytesAvailable(CircularBuf_t *b) { return b->n; }
static void CircularBuf_Reset(CircularBuf_t *b) { b->n = 0; }
int UsbCdc_Wrapper_Write(uint8_t* buf, uint32_t len);
/* The driver write: arms a transfer. By default it completes at once onto the
 * wire (as FinalizeWrite would: handle and claim released); with gHold it
 * stays armed. */
static USB_DEVICE_CDC_RESULT USB_DEVICE_CDC_Write(int idx, int *h, uint8_t *buf,
                                                  uint32_t len, int flags) {
    (void)idx; (void)flags;
    gArms++;
    if (gHold) { *h = 1; return USB_DEVICE_CDC_RESULT_OK; }
    memcpy(gWire + gWireLen, buf, len);
    gWireLen += len;
    *h = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    gRunTimeUsbSttings.writeInProgress = false;
    return USB_DEVICE_CDC_RESULT_OK;
}
/* The submit, as the firmware's CircularBuf does it with a callback: up to
 * `max` bytes are offered to the wrapper, and only what it reports taken
 * leaves the queue. */
static void CircularBuf_ProcessBytes(CircularBuf_t *b, void *u, uint32_t max,
                                     USB_DEVICE_CDC_RESULT *res) {
    (void)u;
    uint32_t k = (b->n < max) ? b->n : max;
    int got = UsbCdc_Wrapper_Write(b->b, k);
    if (got > 0) {
        memmove(b->b, b->b + got, b->n - (uint32_t)got);
        b->n -= (uint32_t)got;
    }
    *res = (USB_DEVICE_CDC_RESULT)got;
}
/* Accepts as much as fits; 0 when full, like the firmware's partial accept. */
static size_t UsbCdc_WriteToBuffer(void *c, const char *d, size_t len) {
    (void)c;
    UsbCdcData_t *u = &gRunTimeUsbSttings;
    size_t room = RING_CAP - u->wCirbuf.n;
    size_t k = (len < room) ? len : room;
    memcpy(u->wCirbuf.b + u->wCirbuf.n, d, k);
    u->wCirbuf.n += (uint32_t)k;
    return k;
}
static int UsbCdc_TxCancel(void) { return DRV_USBHS_TX_CANCEL_DONE; }
static bool sd_card_manager_AbortUsbReply(void) {
    gAbortCalls++;
    if (gSdActive) { gSdMarked = 1; return true; }
    return false;
}
static bool UsbCdc_CallerIsUsbTask(void) { return gOnUsbTask != 0; }
static bool UsbCdc_Flush(UsbCdcData_t *c);
static void UsbCdc_ServiceSessionReset(UsbCdcData_t *c) { (void)c; }
"""

# The statements UsbCdc_ProcessState runs on EVERY pass, before its state
# switch; app_USBDeviceTask runs a pass every tick (check_1385's IDLE rule).
PS_SIG = r"^void\s+UsbCdc_ProcessState\s*\(\s*\)\s*"
FLAG_RE = re.compile(r"^static\s+bool\s+gUsbReopenAbandonedEarly\s*=\s*false\s*;", re.M)

MAIN = r"""
/* What UsbCdc_Flush does that matters here: submit, then (instant) wait. */
static bool UsbCdc_Flush(UsbCdcData_t *c) { gFlushCalls++; return UsbCdc_BeginWrite(c); }
/* SCPI_TransportWrite's retry loop, bounded. */
static void scpi_write_all(const char *d, size_t len) {
    for (int i = 0; i < 64 && len > 0; i++) {
        size_t n = UsbCdc_ScpiWrite(d, len);
        d += n; len -= n;
    }
}
static void queue_raw(const char *d) { (void)UsbCdc_WriteToBuffer(NULL, d, strlen(d)); }
static int wire_has(size_t from, char c) {
    for (size_t i = from; i < gWireLen; i++) { if (gWire[i] == c) return 1; }
    return 0;
}
static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); fails++; } \
                            else { printf("ok   %s\n", what); } } while (0)
int main(void) {
    scpi_t ctx = 0;
    UsbCdcData_t *u = &gRunTimeUsbSttings;
    u->state = USB_CDC_STATE_PROCESS;
    u->writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    u->dmaWriteBufferSize = 4;

    /* 1 */
    u->dtrOpenEdge = true;
    queue_raw("\r\n");
    int r = SCPI_USB_Flush(&ctx);
    CHECK(r == SCPI_RES_OK, "1 latched flush returns OK");
    CHECK(gFlushCalls == 0, "1 latched flush does not reach UsbCdc_Flush");
    CHECK(u->wCirbuf.n == 0 && gWireLen == 0, "1 the queued line ending is dropped, not sent");
    CHECK(gUsbWriteDropBytes == 2, "1 the drop is counted in UsbWriteDropBytes");
    /* 2 */
    UsbCdc_ServiceReopenEdge(u);
    CHECK(!u->dtrOpenEdge, "2 servicing the edge clears the latch");
    CHECK(gUsbReopenAborts == 1, "2 the edge is counted once in UsbReopenAborts");
    /* 3 */
    queue_raw("B-rep");
    r = SCPI_USB_Flush(&ctx);
    CHECK(r == SCPI_RES_OK && gFlushCalls == 1, "3 the next reply is flushed");
    while (u->wCirbuf.n > 0) { (void)UsbCdc_BeginWrite(u); }
    CHECK(gWireLen == 5 && memcmp(gWire, "B-rep", 5) == 0, "3 the next reply goes out whole");
    CHECK(gUsbWriteDropBytes == 2 && gUsbReopenAborts == 1, "3 nothing more is counted");
    /* 4 */
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gUsbReopenAborts == 1, "4 no latch: servicing counts nothing");
    queue_raw("xy");
    r = SCPI_USB_Flush(&ctx);
    CHECK(gFlushCalls == 2 && gUsbWriteDropBytes == 2 && gWireLen == 7,
          "4 no latch: a plain flush");
    /* 5 */
    u->dtrOpenEdge = true;
    r = SCPI_USB_Flush(&ctx);
    CHECK(r == SCPI_RES_OK && gFlushCalls == 2, "5 latched, empty queue: still no flush");
    CHECK(gUsbWriteDropBytes == 2, "5 latched, empty queue: nothing dropped");
    UsbCdc_ServiceReopenEdge(u);
    CHECK(!u->dtrOpenEdge && gUsbReopenAborts == 1,
          "5 an edge that dropped nothing is not counted");

    /* 6: `UNIT1;UNIT2` from A; A leaves during UNIT2's run; B then asks. */
    size_t w0 = gWireLen;
    uint64_t d0 = gUsbWriteDropBytes;
    scpi_write_all("AAAAAAAAAAAA", 12);            /* UNIT1, before the edge */
    size_t before = gWireLen - w0;
    uint32_t queuedAtEdge = u->wCirbuf.n;
    u->dtrOpenEdge = true;                         /* A closes, B opens */
    size_t edgeAt = gWireLen;
    scpi_write_all("aaaaaaaaaaaaaaaa", 16);        /* UNIT2, after the edge */
    (void)UsbCdc_BeginWrite(u);                    /* the submit after SCPI_Input */
    r = SCPI_USB_Flush(&ctx);                      /* end of A's line */
    UsbCdc_ServiceReopenEdge(u);                   /* after FinalizeRead */
    scpi_write_all("B1\r\n", 4);                   /* B's reply */
    r = SCPI_USB_Flush(&ctx);
    while (u->wCirbuf.n > 0) { (void)UsbCdc_BeginWrite(u); }
    CHECK(before > 0 && queuedAtEdge > 0 && before + queuedAtEdge == 12,
          "6 setup: UNIT1 overfilled the ring -- part pumped to A, the rest queued at the edge");
    CHECK(gWireLen - edgeAt == 4 && memcmp(gWire + edgeAt, "B1\r\n", 4) == 0,
          "6 after the edge the wire carries B's reply and nothing else");
    CHECK(!wire_has(edgeAt, 'A') && !wire_has(edgeAt, 'a'),
          "6 none of A's bytes is sent after the edge");
    CHECK(gUsbWriteDropBytes - d0 == queuedAtEdge + 16,
          "6 what was queued at the edge and the 16 written after it are all counted");
    CHECK(gUsbReopenAborts == 2, "6 the edge is counted once");

    /* 7 */
    u->dtrOpenEdge = true;
    w0 = gWireLen; d0 = gUsbWriteDropBytes;
    size_t n7 = UsbCdc_ScpiWrite("zzzzzz", 6);
    CHECK(n7 == 6, "7 a latched write returns len (no retry)");
    CHECK(u->wCirbuf.n == 0 && gWireLen == w0, "7 ... queues nothing and submits nothing");
    CHECK(gUsbWriteDropBytes - d0 == 6, "7 ... and counts len");
    UsbCdc_ServiceReopenEdge(u);

    /* 8 */
    queue_raw("AAAAA");
    u->dtrOpenEdge = true;
    w0 = gWireLen; d0 = gUsbWriteDropBytes;
    bool ok8 = UsbCdc_BeginWrite(u);
    CHECK(ok8 && gWireLen == w0, "8 a latched submit on the USB task sends nothing");
    CHECK(u->wCirbuf.n == 0 && gUsbWriteDropBytes - d0 == 5, "8 ... and drops and counts the queue");
    UsbCdc_ServiceReopenEdge(u);

    /* 9 */
    queue_raw("AAA");
    u->dtrOpenEdge = true;
    w0 = gWireLen; d0 = gUsbWriteDropBytes;
    gOnUsbTask = 0;
    bool ok9 = UsbCdc_BeginWrite(u);
    gOnUsbTask = 1;
    CHECK(ok9 && gWireLen == w0, "9 a latched submit on another task sends nothing");
    CHECK(u->wCirbuf.n == 3 && gUsbWriteDropBytes == d0, "9 ... and leaves the queue to the edge");
    UsbCdc_ServiceReopenEdge(u);
    CHECK(u->wCirbuf.n == 0 && gUsbWriteDropBytes - d0 == 3 && gWireLen == w0,
          "9 the USB task's edge service drops and counts it");

    /* 10: no RX from B at all; only the USB task's idle pass runs. */
    u->dtrOpenEdge = true;
    d0 = gUsbWriteDropBytes;
    gOnUsbTask = 0;
    queue_raw("S1");                       /* another task, while latched */
    (void)UsbCdc_BeginWrite(u);
    gOnUsbTask = 1;
    w0 = gWireLen;
    usb_task_idle_pass();                  /* one loop iteration, no command */
    CHECK(!u->dtrOpenEdge, "10 one idle pass clears the latch with no RX from B");
    CHECK(u->wCirbuf.n == 0 && gUsbWriteDropBytes - d0 == 2 && gWireLen == w0,
          "10 ... dropping what was queued while it was set");
    gOnUsbTask = 0;
    queue_raw("S2S2");                     /* output after the pass */
    (void)UsbCdc_BeginWrite(u);
    gOnUsbTask = 1;
    CHECK(gWireLen - w0 == 4 && memcmp(gWire + w0, "S2S2", 4) == 0,
          "10 later output reaches B");

    /* 11 (audit r5): the edge lands after BeginWrite's check, while it waits
     * for wMutex; transfers stay armed instead of completing at once. */
    queue_raw("AAA");
    gHold = 1;
    int arms0 = gArms;
    w0 = gWireLen; d0 = gUsbWriteDropBytes;
    gEdgeOnTake = 1;
    bool ok11 = UsbCdc_BeginWrite(u);
    CHECK(ok11 && u->dtrOpenEdge, "11 setup: BeginWrite passed its check, then the edge landed");
    CHECK(gArms == arms0 && u->writeTransferHandle == USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID &&
          !u->writeInProgress, "11 an edge after the check, before the arm: nothing is armed");
    CHECK(u->wCirbuf.n == 3 && gWireLen == w0 && gUsbWriteDropBytes == d0,
          "11 ... A's bytes stay queued, unsent and not yet counted");
    UsbCdc_ServiceReopenEdge(u);
    CHECK(u->wCirbuf.n == 0 && gUsbWriteDropBytes - d0 == 3,
          "11 the edge service drops and counts them");
    queue_raw("B2");
    (void)UsbCdc_BeginWrite(u);
    CHECK(gArms == arms0 + 1 && u->writeTransferHandle == 1 && u->wCirbuf.n == 0 &&
          memcmp(u->dmaWriteBuffer, "B2", 2) == 0, "11 B's next output is armed");
    gHold = 0;
    u->writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    u->writeInProgress = false;

    /* 12: ORDER at the recovery. */
    gSdActive = 1; gSdMarked = 0;
    u->dtrOpenEdge = true;
    uint32_t ab0 = gUsbReopenAborts;
    gSdLanded = 99; gSdOnGive = 1;
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gSdOnGive == 0 && gSdMarked, "12 setup: the recovery gave wMutex back and marked the SD reply");
    CHECK(gSdLanded == 0 && u->wCirbuf.n == 0,
          "12 an SD chunk offered after the recovery's reset is refused (marked first)");
    CHECK(gUsbReopenAborts - ab0 == 1, "12 the abandoned SD reply is counted once");
    gSdActive = 0; gSdMarked = 0;                  /* sd_card_manager_TryClaim */

    /* 13: ORDER at the in-command abandon (the pumped SD:LISt? wait). */
    gSdActive = 1;
    u->dtrOpenEdge = true;
    ab0 = gUsbReopenAborts;
    gSdLanded = 99; gSdOnGive = 1;
    bool r13 = UsbCdc_ReopenAbandonInCommand();
    CHECK(r13 && gSdOnGive == 0 && gSdMarked, "13 setup: the abandon gave wMutex back and marked the SD reply");
    CHECK(gSdLanded == 0 && u->wCirbuf.n == 0,
          "13 an SD chunk offered after the in-command reset is refused (marked first)");
    gSdActive = 0;                     /* the listing ends before the recovery */
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gUsbReopenAborts - ab0 == 1,
          "13 counted once, through the early mark (the SD reply had ended by the recovery)");
    gSdActive = 0; gSdMarked = 0;

    /* 14: the transport's drop leaves the SD reply alone; the recovery still
     * catches what the SD reply queues after it. */
    gSdActive = 1;
    u->dtrOpenEdge = true;
    ab0 = gUsbReopenAborts;
    int calls0 = gAbortCalls, arms14 = gArms;
    w0 = gWireLen; d0 = gUsbWriteDropBytes;
    (void)UsbCdc_ScpiWrite("zz", 2);               /* a reply written in-command */
    r = SCPI_USB_Flush(&ctx);
    (void)UsbCdc_BeginWrite(u);
    CHECK(gAbortCalls == calls0 && !gSdMarked,
          "14 the transport's in-command drop does not call into sd_card_manager");
    size_t sd14 = UsbCdc_WriteToBufferUnless("SDSD", 4, sd_reply_abandoned);
    gOnUsbTask = 0;
    (void)UsbCdc_BeginWrite(u);                    /* another task tries to send it */
    gOnUsbTask = 1;
    CHECK(sd14 == 4 && u->wCirbuf.n == 4 && gArms == arms14 && gWireLen == w0,
          "14 an SD chunk queued after that drop is not armed while the latch is set");
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gSdMarked && u->wCirbuf.n == 0 && gUsbWriteDropBytes - d0 == 2 + 4,
          "14 the recovery marks the SD reply, then drops and counts its chunk");
    CHECK(gUsbReopenAborts - ab0 == 1, "14 the edge is counted once");
    gSdActive = 0; gSdMarked = 0;
    queue_raw("B3");
    while (u->wCirbuf.n > 0) { (void)UsbCdc_BeginWrite(u); }
    CHECK(gWireLen - w0 == 2 && memcmp(gWire + w0, "B3", 2) == 0,
          "14 after the edge the wire carries B's reply and nothing of the SD reply");

    CHECK(gMutexHeld == 0, "the mutex is always given back");
    CHECK(gCritDepth == 0, "every critical section is left");
    printf("test_1385_reopen_flush: %d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""


def build_source(usb_src):
    code = usb_src.replace("\r\n", "\n")
    m = FLAG_RE.search(code)
    if m is None:
        raise ValueError("gUsbReopenAbandonedEarly definition not found")
    parts = [PRELUDE]
    for decl, sig in SIGS:
        if decl is None:
            parts.append(m.group(0) + "\n")
        else:
            parts.append(decl + " " + function_body(code, sig) + "\n")
    ps = function_body(code, PS_SIG)
    k = ps.find("switch")
    if k < 0:
        raise ValueError("UsbCdc_ProcessState: no state switch")
    parts.append("static void usb_task_idle_pass(void) {" + ps[1:k] + "}\n")
    return "\n".join(parts) + MAIN


def compile_run(text, workdir):
    src = os.path.join(workdir, "t1385_flush.c")
    exe = os.path.join(workdir, "t1385_flush")
    with open(src, "w", encoding="utf-8") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    cp = subprocess.run([cc, "-std=c11", "-O0", "-Wall", "-Werror=implicit-function-declaration",
                         "-o", exe, src], capture_output=True, text=True)
    if cp.returncode != 0:
        return None, "compile failed:\n" + cp.stderr[-3000:]
    rp = subprocess.run([exe], capture_output=True, text=True)
    return rp.returncode, rp.stdout


BW_GATE = ("    if (client->dtrOpenEdge) {\n"
           "        if (UsbCdc_CallerIsUsbTask()) {\n"
           "            (void)UsbCdc_ReopenDropInCommand();\n"
           "        }\n"
           "        return true;\n"
           "    }\n")
ARM_GATE = ("    if (gRunTimeUsbSttings.dtrOpenEdge) {\n"
            "        taskEXIT_CRITICAL();\n"
            "        return 0;\n"
            "    }\n")
SW_GATE = ("    if (UsbCdc_CallerIsUsbTask() && UsbCdc_ReopenDropInCommand()) {\n"
           "        UsbCdc_ReopenSwallowWrite(len);\n"
           "        return len;\n"
           "    }\n")

MUTANTS = [
    ("flush check removed",
     "    if (UsbCdc_ReopenDropInCommand()) {\n        return SCPI_RES_OK;\n    }\n\n", ""),
    ("flush check flushes anyway",
     "    if (UsbCdc_ReopenDropInCommand()) {\n        return SCPI_RES_OK;\n    }\n",
     "    if (UsbCdc_ReopenDropInCommand()) {\n        (void)UsbCdc_Flush(&gRunTimeUsbSttings);\n"
     "        return SCPI_RES_OK;\n    }\n"),
    ("edge service no longer clears the latch",
     "        client->dtrOpenEdge = false;\n        UsbCdc_ReopenRecover(client);\n",
     "        UsbCdc_ReopenRecover(client);\n"),
    ("drop not counted",
     "        UsbCdc_CountWriteDrop((uint64_t)(dropped ? inFlight : 0U) + (uint64_t)queued);\n",
     "        (void)inFlight;\n"),
    ("early drop not remembered (transport drop)",
     "    if (UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings) > 0) {\n"
     "        gUsbReopenAbandonedEarly = true;\n    }\n",
     "    (void)UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings);\n"),
    # r5
    ("submit gate removed", BW_GATE, ""),
    ("submit gate does not drop on the USB task", BW_GATE,
     "    if (client->dtrOpenEdge) {\n        return true;\n    }\n"),
    ("submit gate drops from any task", BW_GATE,
     "    if (client->dtrOpenEdge) {\n"
     "        (void)UsbCdc_ReopenDropInCommand();\n"
     "        return true;\n"
     "    }\n"),
    ("write gate removed", SW_GATE, ""),
    ("swallowed write not counted",
     "    UsbCdc_CountWriteDrop((uint64_t)len);\n    gUsbReopenAbandonedEarly = true;\n",
     "    gUsbReopenAbandonedEarly = true;\n"),
    ("drop counter ignores its argument",
     "    gUsbWriteDropBytes += n;\n", "    gUsbWriteDropBytes += 0U * n;\n"),
    # Any one gate keeps row 6 green (defence in depth); with ALL THREE gone
    # the r4 leak is back, and row 6 is the row that must say so.
    ("idle-pass edge service removed",
     "    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);   /* fw#1361 item 4 */\n", ""),
    # r6: the arm's own check, inside the wrapper's critical section.
    ("arm check removed", ARM_GATE, ""),
    ("arm check takes the bytes it refuses", ARM_GATE,
     ARM_GATE.replace("return 0;", "return (int)len;")),
    ("early drop not remembered (in-command abandon)",
     "    if (aborted || (dropped > 0)) {\n        gUsbReopenAbandonedEarly = true;\n    }\n", ""),
    # r8: the ordering rule, and the transport's independence from the SD side.
    ("recovery resets the queue BEFORE marking the SD reply",
     "    bool aborted = sd_card_manager_AbortUsbReply();\n"
     "    int dropped = UsbCdc_ReopenDropWrites(client);\n",
     "    int dropped = UsbCdc_ReopenDropWrites(client);\n"
     "    bool aborted = sd_card_manager_AbortUsbReply();\n"),
    ("in-command abandon resets the queue BEFORE marking the SD reply",
     "    bool aborted = sd_card_manager_AbortUsbReply();\n"
     "    int dropped = UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings);\n",
     "    int dropped = UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings);\n"
     "    bool aborted = sd_card_manager_AbortUsbReply();\n"),
    ("transport drop marks the SD reply again (the #1353 reach)",
     "    if (UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings) > 0) {\n",
     "    (void)sd_card_manager_AbortUsbReply();\n"
     "    if (UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings) > 0) {\n"),
    ("transport drop does not drop",
     "    if (UsbCdc_ReopenDropWrites(&gRunTimeUsbSttings) > 0) {\n"
     "        gUsbReopenAbandonedEarly = true;\n    }\n", ""),
    ("all three gates removed (the r4 leak)",
     [(BW_GATE, ""), (SW_GATE, ""), (ARM_GATE, "")], None),
]


def mutate(src, old, new):
    s = src.replace("\r\n", "\n")
    pairs = old if isinstance(old, list) else [(old, new)]
    for o, n in pairs:
        if s.count(o) != 1:
            raise ValueError("mutant anchor found %d times: %r" % (s.count(o), o[:60]))
        s = s.replace(o, n)
    return s


def main(argv):
    usb_path = USB
    if "--usb" in argv:
        usb_path = argv[argv.index("--usb") + 1]
    usb = open(usb_path, newline="", errors="replace").read()
    with tempfile.TemporaryDirectory() as wd:
        rc, out = compile_run(build_source(usb), wd)
        if "--mutants" not in argv:
            print(out, end="")
            return 0 if rc == 0 else 1
        if rc != 0:
            print("mutants: CONTROL FAILS, no mutant is meaningful:\n" + out)
            return 1
        bad = 0
        for name, old, new in MUTANTS:
            try:
                mrc, mout = compile_run(build_source(mutate(usb, old, new)), wd)
            except ValueError as e:
                print("mutant SETUP FAILED: %s: %s" % (name, e)); bad += 1; continue
            if mrc is None:
                print("mutant SETUP FAILED (did not compile): %s" % name); bad += 1
            elif mrc != 0:
                fl = [l for l in mout.splitlines() if l.startswith("FAIL")]
                if name.startswith("all three gates") and \
                        "FAIL 6 none of A's bytes is sent after the edge" not in fl:
                    print("mutant killed by the WRONG row: %s  (%s)" % (name, fl[:1])); bad += 1
                else:
                    print("mutant killed: %s  (%s)" % (name, fl[0] if fl else "?"))
            else:
                print("mutant SURVIVED: %s" % name); bad += 1
        print("mutants: %d, %d failure(s)" % (len(MUTANTS), bad))
        return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
