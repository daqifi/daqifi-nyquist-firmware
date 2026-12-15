#!/usr/bin/env python3
"""fw#1490: a DTR edge, in either direction, ends a USB-task write wait at the
edge and cancels the previous opener's armed transfer there, instead of
leaving it to complete to the next opener while the wait sleeps.

#1472 bounded the leak to one dmaWriteBufferSize and armed nothing once a
reopen was latched, but nothing reacted AT the edge: the DTR handler only set
the latch, and the waits looked at it between steps or not at all. Its round-5
audit's two HIGHs were (1) a listing abandoned with a transfer armed, and
(2) the final SCPI_USB_Flush blocked in UsbCdc_WaitForWrite while the armed
reply completed to the new opener.

Extracts the REAL functions from firmware/src/services/UsbCdc/UsbCdc.c through
test_1385_reopen_flush's extractor -- its list, plus UsbCdc_WaitSeesDtrEdge,
UsbCdc_WaitForWrite, UsbCdc_Flush and UsbCdc_FlushWriteBuffer -- with host
stand-ins: transfers that stay armed until the model completes them, a driver
cancel that completes the aborted transfer as the real abort does
(DRV_USBHS_DEVICE_EndpointTxCancel -> WRITE_COMPLETE(ABORTED) ->
UsbCdc_FinalizeWrite clears the handle), and a wait step that advances a fake
tick and can deliver a scripted DTR edge exactly as the CDC event handler
stores it (the latch, then the CDC state). Nothing is copied by hand.

Rows:
  1. RISE during the final flush (audit r5 HIGH 2): a reply armed and held,
     SCPI_USB_Flush blocked in UsbCdc_WaitForWrite, a 0 -> 1 edge at step 3.
     The wait returns at the edge (no further step), the armed transfer is
     cancelled, nothing reaches the wire, the drop is counted in
     UsbWriteDropBytes, and servicing the edge counts UsbReopenAborts once.
  2. FALL during the same wait: the 1 -> 0 edge (latch + CDC state WAIT).
     The transfer is cancelled AT THE FALL -- before any next opener exists
     -- and servicing the fall clears its latch WITHOUT counting (the counter
     counts opens); the next open counts the cycle exactly once.
  3. FlushWriteBuffer's inner wait: bytes queued past one transfer, the
     first armed and held, an edge at step 2: it returns false, cancels the
     armed transfer and drops the queue, and nothing reaches the wire.
  4. Control: no edge, the transfer completes at step 3: the wait returns
     true, nothing is cancelled or dropped, and nothing is counted.
  5. Another task (the TCP STOP flush) waiting when the edge lands: it stops
     waiting, but cancels and drops nothing -- that is the USB task's, whose
     edge service then drops and counts it.
  6. A fall and a rise latched in one pass: one service handles the fall
     first, then the rise, and the cycle is counted once.
  7. The pumped SD wait's check (UsbCdc_ReopenAbandonInCommand) fires on a
     FALL alone: it abandons the USB SD reply and drops the writes.
  8. A rise with nothing pending: the wait is not entered (no transfer), the
     edge service counts nothing -- an idle reopen is not an abort.
  9. A fall serviced between commands with output still queued (no wait
     saw it): the service drops and counts the bytes, and only the next
     open counts UsbReopenAborts.
 10. The same fall while a USB SD reply is running: the SD abort SUCCEEDS,
     and the queued bytes are still dropped -- the abort only marks the
     producer and cancels no transfer (fw#1503 r1).

Wiring (static):
  WAITS every loop whose body steps through UsbCdc_WriteWaitStep checks
        UsbCdc_WaitSeesDtrEdge(client) before the step (keyed on the step
        helper, so a wait added later is covered).
  Out of scope, disclosed: UsbCdc_ResizeWriteBuffer's and the SCPI buffer
        re-partition's 1-tick waits for the DMA to finish before a buffer
        swap (#486). Their timeout aborts the swap, so "stop at an edge" is
        not their meaning; the armed transfer stays inside #1472's bound.
On the CDC event handler's SET_CONTROL_LINE_STATE case:
  EDGE  the fall stores `dtrFell = true` and the rise `dtrOpenEdge = true`;
  WAKE  UsbCdc_WakeUsbTask() is called inside `if (dtrEdge)`, AFTER the
        last CDC-state store of the case and BEFORE USB_DEVICE_ControlStatus,
        behind a compiler barrier -- so the woken step sees the latch and the
        state. UsbCdc_WakeUsbTask has exactly two callers in the tree
        (FinalizeWrite and this case): the #185 single-slot contract.
On UsbCdc_ServiceReopenEdge:
  DROP  the fall branch drops as its own statement
        (`int dropped = UsbCdc_ReopenDropWrites(client);`), never as the
        operand of a short-circuit, as its two siblings do (fw#1503 r1).

--mutants applies each mutant to the source and requires the run to FAIL.
"""
import argparse
import os
import re
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import test_1385_reopen_flush as t1385  # noqa: E402  one extractor, one prelude
from check_1399_list_timeout_framing import (  # noqa: E402
    brace_body, function_body, strip_comments)

USB = t1385.USB

EXTRA_SIGS_AFTER_DROPIN = [
    ("static bool UsbCdc_WaitSeesDtrEdge(UsbCdcData_t* client)",
     r"^static\s+bool\s+UsbCdc_WaitSeesDtrEdge\s*\([^)]*\)\s*(?=\{)"),
]
EXTRA_SIGS_TAIL = [
    ("static bool UsbCdc_WaitForWrite(UsbCdcData_t* client)",
     r"^static\s+bool\s+UsbCdc_WaitForWrite\s*\([^)]*\)\s*(?=\{)"),
    ("static bool UsbCdc_Flush(UsbCdcData_t* client)",
     r"^static\s+bool\s+UsbCdc_Flush\s*\([^)]*\)\s*(?=\{)"),
    ("bool UsbCdc_FlushWriteBuffer(void)",
     r"^bool\s+UsbCdc_FlushWriteBuffer\s*\(\s*void\s*\)\s*(?=\{)"),
]


def sigs():
    out = []
    for decl, sig in t1385.SIGS:
        out.append((decl, sig))
        if decl is not None and "UsbCdc_ReopenDropInCommand" in decl:
            out += EXTRA_SIGS_AFTER_DROPIN
    return out + EXTRA_SIGS_TAIL


# test_1385's prelude, with what the waits need. Each replacement must apply
# exactly once, so a drift in that prelude fails loudly here.
PRELUDE_EDITS = [
    ("    volatile bool writeInProgress;\n",
     "    volatile bool writeInProgress;\n    volatile bool writeStalled;\n"),
    ("enum { USB_CDC_STATE_PROCESS = 1, USB_CDC_STATE_BEGIN_CLOSE = 2 };",
     "enum { USB_CDC_STATE_PROCESS = 1, USB_CDC_STATE_BEGIN_CLOSE = 2,\n"
     "       USB_CDC_STATE_WAIT = 3 };"),
    ("static int UsbCdc_TxCancel(void) { return DRV_USBHS_TX_CANCEL_DONE; }",
     "static int gCancels;\n"
     "/* The real abort completes the IRP: WRITE_COMPLETE(ABORTED) runs\n"
     " * UsbCdc_FinalizeWrite, which clears the handle and the claim. */\n"
     "static int UsbCdc_TxCancel(void) {\n"
     "    gCancels++;\n"
     "    gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;\n"
     "    gRunTimeUsbSttings.writeBufferLength = 0;\n"
     "    gRunTimeUsbSttings.writeInProgress = false;\n"
     "    return DRV_USBHS_TX_CANCEL_DONE;\n"
     "}"),
    ("static bool UsbCdc_Flush(UsbCdcData_t *c);",
     "static bool UsbCdc_Flush(UsbCdcData_t *c);\n"
     "static bool UsbCdc_WaitForWrite(UsbCdcData_t* client);\n"
     "typedef uint32_t TickType_t;\n"
     "static TickType_t gTick;\n"
     "static TickType_t xTaskGetTickCount(void) { return gTick; }\n"
     "#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))\n"
     "#define portTICK_PERIOD_MS 1u\n"
     "#define LOG_E_ONCE(...) ((void)0)\n"
     "#define USBCDC_WRITE_STALL_MS 1000u\n"
     "static uint32_t gUsbWriteStalledSinceMs;\n"
     "/* The scripted wait: step k (1-based) of the current wait may deliver a\n"
     " * DTR edge exactly as the CDC event handler stores it (latch, then CDC\n"
     " * state), or complete the armed transfer. */\n"
     "static int gSteps, gEdgeAt, gEdgeFall, gCompleteAt, gStepsAfterEdge, gEdgeSeen;\n"
     "static bool UsbCdc_WriteWaitBegin(void) { gSteps = 0; return gOnUsbTask != 0; }\n"
     "static void UsbCdc_WriteWaitStep(bool notified, TickType_t t) {\n"
     "    (void)notified;\n"
     "    gTick += t; gSteps++;\n"
     "    if (gEdgeSeen) { gStepsAfterEdge++; }\n"
     "    if (gSteps == gEdgeAt) {\n"
     "        gEdgeSeen = 1;\n"
     "        if (gEdgeFall) {\n"
     "            gRunTimeUsbSttings.dtrFell = true;\n"
     "            gRunTimeUsbSttings.state = USB_CDC_STATE_WAIT;\n"
     "        } else {\n"
     "            gRunTimeUsbSttings.dtrOpenEdge = true;\n"
     "            gRunTimeUsbSttings.state = USB_CDC_STATE_PROCESS;\n"
     "        }\n"
     "    }\n"
     "    if (gSteps == gCompleteAt) {\n"
     "        memcpy(gWire + gWireLen, gRunTimeUsbSttings.dmaWriteBuffer,\n"
     "               gRunTimeUsbSttings.writeBufferLength);\n"
     "        gWireLen += gRunTimeUsbSttings.writeBufferLength;\n"
     "        gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;\n"
     "        gRunTimeUsbSttings.writeBufferLength = 0;\n"
     "        gRunTimeUsbSttings.writeInProgress = false;\n"
     "    }\n"
     "}\n"),
]

MAIN = r"""
static void queue_raw(const char *d) { (void)UsbCdc_WriteToBuffer(NULL, d, strlen(d)); }
static void reset(void) {
    UsbCdcData_t *u = &gRunTimeUsbSttings;
    u->state = USB_CDC_STATE_PROCESS;
    u->writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    u->writeBufferLength = 0;
    u->writeInProgress = false;
    u->writeStalled = false;
    u->dtrOpenEdge = false;
    u->dtrFell = false;
    u->wCirbuf.n = 0;
    u->dmaWriteBufferSize = 4;
    gWireLen = 0; gCancels = 0; gHold = 0; gOnUsbTask = 1;
    gSteps = 0; gEdgeAt = 0; gEdgeFall = 0; gCompleteAt = 0;
    gStepsAfterEdge = 0; gEdgeSeen = 0;
    gUsbWriteDropBytes = 0; gUsbReopenAborts = 0;
    gUsbReopenAbandonedEarly = false;
    gSdActive = 0; gSdMarked = 0; gAbortCalls = 0;
}
static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); fails++; } \
                            else { printf("ok   %s\n", what); } } while (0)
int main(void) {
    scpi_t ctx = 0;
    UsbCdcData_t *u = &gRunTimeUsbSttings;

    /* 1: RISE during the final flush */
    reset();
    queue_raw("ab"); gHold = 1; gEdgeAt = 3; gEdgeFall = 0;
    (void)SCPI_USB_Flush(&ctx);
    CHECK(gEdgeSeen && gStepsAfterEdge == 0, "1 the wait returns at the rise, with no further step");
    CHECK(gCancels == 1, "1 the armed reply is cancelled at the rise");
    CHECK(u->writeTransferHandle == USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID, "1 nothing is left armed");
    CHECK(gWireLen == 0, "1 nothing reached the wire");
    CHECK(gUsbWriteDropBytes == 2, "1 the cancelled reply is counted in UsbWriteDropBytes");
    UsbCdc_ServiceReopenEdge(u);
    CHECK(!u->dtrOpenEdge && gUsbReopenAborts == 1, "1 servicing the open counts it once");

    /* 2: FALL during the same wait */
    reset();
    queue_raw("ab"); gHold = 1; gEdgeAt = 3; gEdgeFall = 1;
    (void)SCPI_USB_Flush(&ctx);
    CHECK(gEdgeSeen && gStepsAfterEdge == 0, "2 the wait returns at the fall, with no further step");
    CHECK(gCancels == 1 && gWireLen == 0, "2 the armed reply is cancelled AT THE FALL");
    CHECK(gUsbWriteDropBytes == 2, "2 the drop is counted in UsbWriteDropBytes");
    UsbCdc_ServiceReopenEdge(u);
    CHECK(!u->dtrFell, "2 servicing the fall clears its latch");
    CHECK(gUsbReopenAborts == 0, "2 a fall is not counted as an open");
    u->dtrOpenEdge = true; u->state = USB_CDC_STATE_PROCESS;
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gUsbReopenAborts == 1, "2 the next open counts the cycle once");

    /* 3: FlushWriteBuffer's inner wait */
    reset();
    queue_raw("abcdef"); gHold = 1; gEdgeAt = 2; gEdgeFall = 0;
    bool fr = UsbCdc_FlushWriteBuffer();
    CHECK(!fr, "3 the flush stops at the edge");
    CHECK(gCancels == 1 && u->wCirbuf.n == 0 && gWireLen == 0,
          "3 the armed chunk is cancelled and the queue dropped, nothing sent");
    CHECK(gUsbWriteDropBytes == 6, "3 every byte is counted (4 armed + 2 queued)");

    /* 4: control -- no edge, the transfer completes */
    reset();
    queue_raw("ab"); gHold = 1; gCompleteAt = 3;
    (void)SCPI_USB_Flush(&ctx);
    CHECK(gCancels == 0 && gUsbWriteDropBytes == 0, "4 no edge: nothing cancelled or dropped");
    CHECK(gWireLen == 2 && memcmp(gWire, "ab", 2) == 0, "4 the reply reaches the wire");
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gUsbReopenAborts == 0, "4 nothing counted");

    /* 5: another task's wait */
    reset();
    queue_raw("abcdef"); gHold = 1; gEdgeAt = 2; gEdgeFall = 0; gOnUsbTask = 0;
    fr = UsbCdc_FlushWriteBuffer();
    CHECK(!fr && gStepsAfterEdge == 0, "5 another task stops waiting at the edge");
    CHECK(gCancels == 0 && u->wCirbuf.n == 2 && gUsbWriteDropBytes == 0,
          "5 ... but cancels and drops nothing itself");
    gOnUsbTask = 1;
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gCancels == 1 && u->wCirbuf.n == 0 && gUsbWriteDropBytes == 6 && gUsbReopenAborts == 1,
          "5 the USB task's edge service drops and counts it");

    /* 6: a fall and a rise in one pass */
    reset();
    queue_raw("ab"); gHold = 1;
    (void)UsbCdc_BeginWrite(u);
    u->dtrFell = true; u->dtrOpenEdge = true;
    UsbCdc_ServiceReopenEdge(u);
    CHECK(!u->dtrFell && !u->dtrOpenEdge, "6 one service clears both latches");
    CHECK(gCancels == 1 && gUsbReopenAborts == 1, "6 the cycle is cancelled and counted once");

    /* 7: the pumped SD wait's check fires on a fall alone */
    reset();
    gSdActive = 1; queue_raw("ab");
    u->dtrFell = true;
    CHECK(UsbCdc_ReopenAbandonInCommand(), "7 a fall alone is seen by the pumped wait's check");
    CHECK(gSdMarked && u->wCirbuf.n == 0, "7 the SD reply is abandoned and the writes dropped");

    /* 8: an idle reopen */
    reset();
    u->dtrFell = true;
    UsbCdc_ServiceReopenEdge(u);
    u->dtrOpenEdge = true;
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gUsbReopenAborts == 0 && gCancels == 0, "8 an idle close and reopen counts nothing");

    /* 9: a fall serviced BETWEEN commands, with output still queued (no
     * wait saw it): the service itself drops it, counts the bytes, and
     * leaves the open count to the next open. */
    reset();
    queue_raw("abc");
    u->dtrFell = true; u->state = USB_CDC_STATE_WAIT;
    UsbCdc_ServiceReopenEdge(u);
    CHECK(u->wCirbuf.n == 0 && gUsbWriteDropBytes == 3, "9 the fall service drops and counts the queued bytes");
    CHECK(gUsbReopenAborts == 0, "9 ... without counting an open");
    u->dtrOpenEdge = true; u->state = USB_CDC_STATE_PROCESS;
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gUsbReopenAborts == 1, "9 the next open counts it once");

    /* 10 (fw#1503 r1): a fall serviced while a USB SD reply is running. The
     * abort SUCCEEDS, and the queued output must still be dropped: the abort
     * only marks the producer, it cancels no transfer. */
    reset();
    gSdActive = 1; queue_raw("abcd");
    u->dtrFell = true; u->state = USB_CDC_STATE_WAIT;
    UsbCdc_ServiceReopenEdge(u);
    CHECK(gSdMarked, "10 the fall abandons the running SD reply");
    CHECK(u->wCirbuf.n == 0 && gUsbWriteDropBytes == 4, "10 ... AND drops the queued bytes although the abort succeeded");
    CHECK(gUsbReopenAborts == 0, "10 ... without counting an open");

    CHECK(gCritDepth == 0, "every critical section is left");
    printf("test_1490_dtr_wait_cancel: %d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""


def build_source(usb_src):
    code = usb_src.replace("\r\n", "\n")
    m = t1385.FLAG_RE.search(code)
    if m is None:
        raise ValueError("gUsbReopenAbandonedEarly definition not found")
    prelude = t1385.PRELUDE
    for old, new in PRELUDE_EDITS:
        if prelude.count(old) != 1:
            raise ValueError("test_1385 prelude drifted: %r found %d times"
                             % (old[:50], prelude.count(old)))
        prelude = prelude.replace(old, new)
    parts = [prelude]
    for decl, sig in sigs():
        if decl is None:
            parts.append(m.group(0) + "\n")
        else:
            parts.append(decl + " " + function_body(code, sig) + "\n")
    return "\n".join(parts) + MAIN


# ---- wiring: the DTR handler -------------------------------------------------
CASE_RE = re.compile(r"case\s+USB_DEVICE_CDC_EVENT_SET_CONTROL_LINE_STATE\s*:")
NEXT_CASE_RE = re.compile(r"\bcase\s+USB_DEVICE_CDC_EVENT_\w+\s*:")
WAKE_RE = re.compile(r"\bUsbCdc_WakeUsbTask\s*\(\s*\)\s*;")
# strip_comments blanks string-literal CONTENT, so the clobber "memory" reads
# as a quoted run of spaces; check_barrier() pins the literal separately.
WAKE_IF_RE = re.compile(r"if\s*\(\s*dtrEdge\s*\)\s*\{\s*__asm__\s+__volatile__\s*\(\s*\"\s*\"\s*:::\s*\"\s*\"\s*\)\s*;\s*UsbCdc_WakeUsbTask\s*\(\s*\)\s*;\s*\}")
BARRIER_RAW_RE = re.compile(r"if\s*\(\s*dtrEdge\s*\)\s*\{\s*__asm__\s+__volatile__\s*\(\s*\"\"\s*:::\s*\"memory\"\s*\)\s*;")
STATE_STORE_RE = re.compile(r"\bgRunTimeUsbSttings\s*\.\s*state\s*=")
FALL_RE = re.compile(r"else\s+if\s*\(\s*!\s*dtrWasLow\s*&&\s*!\s*dtrNowHigh\s*\)\s*\{\s*"
                     r"gRunTimeUsbSttings\s*\.\s*dtrFell\s*=\s*true\s*;\s*dtrEdge\s*=\s*true\s*;\s*\}")
RISE_RE = re.compile(r"if\s*\(\s*dtrWasLow\s*&&\s*dtrNowHigh\s*\)\s*\{\s*"
                     r"gRunTimeUsbSttings\s*\.\s*dtrOpenEdge\s*=\s*true\s*;\s*dtrEdge\s*=\s*true\s*;\s*\}")


STEP_CALL_RE = re.compile(r"\bUsbCdc_WriteWaitStep\s*\(")
STEP_DEF_RE = re.compile(r"^static\s+void\s+UsbCdc_WriteWaitStep\s*\(", re.M)
LOOP_RE = re.compile(r"\b(while|for)\s*\(")
SEES_RE = re.compile(r"\bUsbCdc_WaitSeesDtrEdge\s*\(\s*client\s*\)")


def check_waits(code):
    """WAITS: every loop that steps through UsbCdc_WriteWaitStep (a USB write
    wait) calls UsbCdc_WaitSeesDtrEdge(client) in that loop's body BEFORE the
    step -- so a wait added later cannot sleep through an edge. Keyed on the
    step helper, not on function names: a new wait uses the helper."""
    probs = []
    d = STEP_DEF_RE.search(code)
    if d is None:
        return ["WAITS: UsbCdc_WriteWaitStep is not defined"]
    def_end = code.index("{", d.end()) + len(brace_body(code, d.end()))
    sites = [m.start() for m in STEP_CALL_RE.finditer(code)
             if not (d.start() <= m.start() < def_end)]
    if not sites:
        return ["WAITS: no UsbCdc_WriteWaitStep call site found"]
    for pos in sites:
        best = None
        for lm in LOOP_RE.finditer(code, 0, pos):
            try:
                i = code.index("{", lm.end())
                body = brace_body(code, lm.end())
            except ValueError:
                continue
            if i < pos < i + len(body) and (best is None or i > best[0]):
                best = (i, body)
        line = code.count("\n", 0, pos) + 1
        if best is None:
            probs.append("WAITS: the wait step at line %d is in no loop" % line)
            continue
        i, body = best
        head = body[:pos - i]
        if not SEES_RE.search(head):
            probs.append("WAITS: the wait loop stepping at line %d does not check "
                         "UsbCdc_WaitSeesDtrEdge(client) before the step" % line)
    return probs


def check_wiring(usb_src, others):
    code = strip_comments(usb_src.replace("\r\n", "\n"))
    probs = check_waits(code)
    m = CASE_RE.search(code)
    if m is None:
        return ["EDGE: no SET_CONTROL_LINE_STATE case"]
    n = NEXT_CASE_RE.search(code, m.end())
    case = code[m.end():n.start() if n else len(code)]
    if not RISE_RE.search(case):
        probs.append("EDGE: the rise does not store dtrOpenEdge and dtrEdge")
    if not FALL_RE.search(case):
        probs.append("EDGE: the fall does not store dtrFell and dtrEdge")
    w = WAKE_IF_RE.search(case)
    if w is None:
        probs.append("WAKE: no `if (dtrEdge) { barrier; UsbCdc_WakeUsbTask(); }` in the case")
    else:
        stores = [s.start() for s in STATE_STORE_RE.finditer(case)]
        if not stores or max(stores) > w.start():
            probs.append("WAKE: the wake does not follow every CDC-state store of the case")
        if not BARRIER_RAW_RE.search(usb_src.replace("\r\n", "\n")):
            probs.append('WAKE: the barrier before the wake is not a "memory" clobber')
        cs = case.find("USB_DEVICE_ControlStatus")
        if cs < 0 or cs < w.end():
            probs.append("WAKE: the wake is not ahead of USB_DEVICE_ControlStatus")
    # DROP (fw#1503 r1): the fall branch calls the drop unconditionally, as
    # its two siblings do -- never as the right operand of a short-circuit.
    body = function_body(code, r"^static\s+void\s+UsbCdc_ServiceReopenEdge\s*\([^)]*\)\s*")
    fall = re.search(r"if\s*\(\s*client->dtrFell\s*\)\s*\{(.*?)\n    \}", body, re.S)
    if fall is None:
        probs.append("DROP: no dtrFell branch in UsbCdc_ServiceReopenEdge")
    else:
        fb = fall.group(1)
        if not re.search(r"^\s*int\s+dropped\s*=\s*UsbCdc_ReopenDropWrites\s*\(\s*client\s*\)\s*;", fb, re.M):
            probs.append("DROP: the fall branch does not drop as its own statement "
                         "(`int dropped = UsbCdc_ReopenDropWrites(client);`)")
        if re.search(r"(\|\||&&)\s*\(?\s*UsbCdc_ReopenDropWrites", fb):
            probs.append("DROP: the fall branch's drop is the operand of a short-circuit")
    callers = len(WAKE_RE.findall(code)) + sum(
        len(WAKE_RE.findall(strip_comments(t))) for t in others.values())
    if callers != 2:
        probs.append("WAKE: UsbCdc_WakeUsbTask has %d call sites, want exactly 2 "
                     "(FinalizeWrite and the DTR handler)" % callers)
    return probs


def compile_and_run(usb_src):
    with tempfile.TemporaryDirectory() as wd:
        rc, out = t1385.compile_run(build_source(usb_src), wd)
    return rc, out


def check(usb_src, others):
    probs = check_wiring(usb_src, others)
    rc, out = compile_and_run(usb_src)
    if rc != 0:
        probs.append("model run failed:\n" + out)
    return probs, out


MUTANTS = [
    ("WaitForWrite loses its edge check",
     "        if (UsbCdc_WaitSeesDtrEdge(client)) {   /* fw#1490 */\n            return false;\n        }\n        if (client->state != USB_CDC_STATE_PROCESS) {\n            return false;\n        }\n        // #525: this loop was UNBOUNDED",
     "        if (client->state != USB_CDC_STATE_PROCESS) {\n            return false;\n        }\n        // #525: this loop was UNBOUNDED"),
    ("FlushWriteBuffer loses its edge check",
     "            if (UsbCdc_WaitSeesDtrEdge(client)) {   /* fw#1490 */\n                return false;\n            }\n            if (client->state != USB_CDC_STATE_PROCESS) {\n                return false;\n            }\n            if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(500)) {",
     "            if (client->state != USB_CDC_STATE_PROCESS) {\n                return false;\n            }\n            if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(500)) {"),
    ("the wait check ignores a fall",
     "    if (!client->dtrOpenEdge && !client->dtrFell) {\n        return false;\n    }\n    if (UsbCdc_CallerIsUsbTask() && (UsbCdc_ReopenDropWrites(client) > 0)) {",
     "    if (!client->dtrOpenEdge) {\n        return false;\n    }\n    if (UsbCdc_CallerIsUsbTask() && (UsbCdc_ReopenDropWrites(client) > 0)) {"),
    ("the wait check stops waiting but cancels nothing",
     "    if (UsbCdc_CallerIsUsbTask() && (UsbCdc_ReopenDropWrites(client) > 0)) {\n        gUsbReopenAbandonedEarly = true;\n    }\n    return true;",
     "    return true;"),
    ("the wait check drops on any task",
     "    if (UsbCdc_CallerIsUsbTask() && (UsbCdc_ReopenDropWrites(client) > 0)) {",
     "    if (UsbCdc_ReopenDropWrites(client) > 0) {"),
    ("the fall service counts a close as an open",
     "        if (aborted || (dropped > 0)) {\n            gUsbReopenAbandonedEarly = true;\n        }\n    }\n    if (client->dtrOpenEdge) {",
     "        if (aborted || (dropped > 0)) {\n            gUsbReopenAborts++;\n        }\n    }\n    if (client->dtrOpenEdge) {"),
    ("the fall service drops only when the SD abort did not (fw#1503 r1)",
     "        bool aborted = sd_card_manager_AbortUsbReply();\n        int dropped = UsbCdc_ReopenDropWrites(client);\n        if (aborted || (dropped > 0)) {",
     "        bool aborted = sd_card_manager_AbortUsbReply();\n        if (aborted || (UsbCdc_ReopenDropWrites(client) > 0)) {"),
    ("the fall service skips the drop entirely",
     "        int dropped = UsbCdc_ReopenDropWrites(client);\n        if (aborted || (dropped > 0)) {",
     "        int dropped = 0;\n        if (aborted || (dropped > 0)) {"),
    ("the fall service never clears its latch",
     "    if (client->dtrFell) {\n        client->dtrFell = false;\n",
     "    if (client->dtrFell) {\n"),
    ("the pumped wait's check ignores a fall",
     "    if (!gRunTimeUsbSttings.dtrOpenEdge && !gRunTimeUsbSttings.dtrFell) {\n        return false;\n    }\n    bool aborted = sd_card_manager_AbortUsbReply();",
     "    if (!gRunTimeUsbSttings.dtrOpenEdge) {\n        return false;\n    }\n    bool aborted = sd_card_manager_AbortUsbReply();"),
    ("WaitForWrite checks the edge only AFTER its step (the model cannot see this)",
     [("        if (UsbCdc_WaitSeesDtrEdge(client)) {   /* fw#1490 */\n            return false;\n        }\n        if (client->state != USB_CDC_STATE_PROCESS) {\n            return false;\n        }\n        // #525: this loop was UNBOUNDED",
       "        if (client->state != USB_CDC_STATE_PROCESS) {\n            return false;\n        }\n        // #525: this loop was UNBOUNDED"),
      ("        UsbCdc_WriteWaitStep(notified, pdMS_TO_TICKS(5));\n",
       "        UsbCdc_WriteWaitStep(notified, pdMS_TO_TICKS(5));\n        if (UsbCdc_WaitSeesDtrEdge(client)) {\n            return false;\n        }\n")], None),
    ("the handler never wakes the task",
     "                UsbCdc_WakeUsbTask();\n            }\n\n            USB_DEVICE_ControlStatus",
     "            }\n\n            USB_DEVICE_ControlStatus"),
    ("the handler latches no fall",
     "                    gRunTimeUsbSttings.dtrFell = true;\n                    dtrEdge = true;\n",
     "                    dtrEdge = true;\n"),
]

# A mutant that MOVES the wake ahead of the state stores (two edits).
WAKE_BLOCK = ("            if (dtrEdge) {\n                __asm__ __volatile__ (\"\" ::: \"memory\");\n"
              "                UsbCdc_WakeUsbTask();\n            }\n")
MOVE_ANCHOR = "            pUsbCdcDataObject->controlLineStateData.dtr = controlLineStateData->dtr;\n"


def mutate(src, old, new):
    """One edit, or with `new` None, `old` is a list of (old, new) applied in
    order -- a mutant that MOVES a statement is two edits."""
    nl = "\r\n" if "\r\n" in src else "\n"
    for o, n in (old if new is None else [(old, new)]):
        o, n = o.replace("\n", nl), n.replace("\n", nl)
        if src.count(o) != 1:
            raise ValueError("mutant anchor found %d times: %r" % (src.count(o), o[:70]))
        src = src.replace(o, n)
    return src


def run_mutants(usb_src, others):
    ok = True
    cases = list(MUTANTS)
    plain = usb_src.replace("\r\n", "\n")
    if plain.count(WAKE_BLOCK) != 1 or plain.count(MOVE_ANCHOR) != 1:
        print("mutant anchor missing: the wake move")
        return False
    moved = plain.replace(WAKE_BLOCK, "").replace(MOVE_ANCHOR, WAKE_BLOCK + MOVE_ANCHOR)
    for name, old, new in cases:
        try:
            m = mutate(usb_src, old, new)
        except ValueError as e:
            print("mutant %s: %s" % (name, e))
            ok = False
            continue
        probs, _ = check(m, others)
        print("mutant %s: %s" % ("killed" if probs else "SURVIVED", name))
        ok = ok and bool(probs)
    probs, _ = check(moved, others)
    print("mutant %s: the wake moved ahead of the state stores" % ("killed" if probs else "SURVIVED"))
    ok = ok and bool(probs)
    return ok


def load_others(root):
    others = {}
    for dp, _, fs in os.walk(root):
        for f in fs:
            if f.endswith((".c", ".h")):
                full = os.path.join(dp, f)
                rel = os.path.relpath(full, root).replace(os.sep, "/")
                if rel != "services/UsbCdc/UsbCdc.c":
                    others[rel] = open(full, newline="", errors="replace").read()
    return others


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--usb", default=USB)
    ap.add_argument("--mutants", action="store_true")
    a = ap.parse_args()
    usb = open(a.usb, newline="", errors="replace").read()
    others = load_others(os.path.normpath(os.path.join(os.path.dirname(a.usb), "../..")))
    if a.mutants:
        return 0 if run_mutants(usb, others) else 1
    probs, out = check(usb, others)
    print(out.rstrip())
    for p in probs:
        print("check-1490: " + p)
    if not probs:
        print("check-1490: a DTR edge ends a USB-task write wait and cancels the "
              "armed transfer there (WAITS, EDGE, WAKE, DROP, model rows 1-10)")
    return 1 if probs else 0


if __name__ == "__main__":
    sys.exit(main())
