#!/usr/bin/env python3
"""#1385 audit r3: the USB SCPI flush drops a reply whose opener has gone, and
the next session's replies flow normally.

Extracts the REAL functions from firmware/src/services/UsbCdc/UsbCdc.c --
SCPI_USB_Flush, UsbCdc_ReopenAbandonInCommand, UsbCdc_ReopenDropWrites,
UsbCdc_ReopenRecover, UsbCdc_ServiceReopenEdge and the early-abandon flag --
into one translation unit with host stand-ins for the queue, the mutex, the
driver cancel and the SD reply abort, compiles it and runs the rows below.
The stand-ins model only what those functions touch; nothing here is copied
from the firmware by hand, so an edit to any of them is what gets tested.

Rows:
  1. latch set, a 2-byte line ending queued (the empty query's CRLF): the
     flush returns OK, does NOT reach UsbCdc_Flush, the queue is empty and
     UsbWriteDropBytes grew by 2;
  2. the edge is then serviced: the latch is clear and UsbReopenAborts grew
     by exactly 1 (the early drop is counted once, even with nothing left);
  3. the next command's reply (5 bytes) is flushed normally: UsbCdc_Flush is
     reached, nothing is dropped, the drop count is unchanged;
  4. no latch at all: a flush is a plain flush and counts nothing;
  5. latch set with nothing queued: the flush still does not flush, drops
     nothing, and servicing the edge does not count an abort.

--mutants applies source mutations to the extracted firmware and requires
each to fail a row (control first: the unmutated source must pass).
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

SIGS = [
    ("static int UsbCdc_ReopenDropWrites(UsbCdcData_t* client)",
     r"^static\s+int\s+UsbCdc_ReopenDropWrites\s*\([^)]*\)\s*"),
    ("static void UsbCdc_ReopenRecover(UsbCdcData_t* client)",
     r"^static\s+void\s+UsbCdc_ReopenRecover\s*\([^)]*\)\s*"),
    ("bool UsbCdc_ReopenAbandonInCommand(void)",
     r"^bool\s+UsbCdc_ReopenAbandonInCommand\s*\(\s*void\s*\)\s*"),
    ("static void UsbCdc_ServiceReopenEdge(UsbCdcData_t* client)",
     r"^static\s+void\s+UsbCdc_ServiceReopenEdge\s*\([^)]*\)\s*"),
    ("static scpi_result_t SCPI_USB_Flush(scpi_t * context)",
     r"^static\s+scpi_result_t\s+SCPI_USB_Flush\s*\([^)]*\)\s*"),
]

PRELUDE = r"""
#include <stdbool.h>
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
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID (-1)
#define DRV_USBHS_TX_CANCEL_DONE 1
typedef struct { uint32_t n; } CircularBuf_t;
typedef struct {
    int wMutex;
    int writeTransferHandle;
    uint32_t writeBufferLength;
    CircularBuf_t wCirbuf;
    volatile bool dtrOpenEdge;
} UsbCdcData_t;
static UsbCdcData_t gRunTimeUsbSttings;
static volatile uint64_t gUsbWriteDropBytes;
static volatile uint32_t gUsbReopenAborts;
static int gFlushCalls, gMutexHeld;
static int xSemaphoreTake(int m, uint32_t t) { (void)m; (void)t; gMutexHeld++; return pdTRUE; }
static void xSemaphoreGive(int m) { (void)m; gMutexHeld--; }
static uint32_t CircularBuf_NumBytesAvailable(CircularBuf_t *b) { return b->n; }
static void CircularBuf_Reset(CircularBuf_t *b) { b->n = 0; }
static int UsbCdc_TxCancel(void) { return DRV_USBHS_TX_CANCEL_DONE; }
static bool sd_card_manager_AbortUsbReply(void) { return false; }
static bool UsbCdc_Flush(UsbCdcData_t *c) { (void)c; gFlushCalls++; return true; }
"""

BODY_RE = re.compile(r"^static\s+bool\s+gUsbReopenAbandonedEarly\s*=\s*false\s*;", re.M)

MAIN = r"""
static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); fails++; } \
                            else { printf("ok   %s\n", what); } } while (0)
int main(void) {
    scpi_t ctx = 0;
    gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;

    /* 1 */
    gRunTimeUsbSttings.dtrOpenEdge = true;
    gRunTimeUsbSttings.wCirbuf.n = 2;
    int r = SCPI_USB_Flush(&ctx);
    CHECK(r == SCPI_RES_OK, "1 latched flush returns OK");
    CHECK(gFlushCalls == 0, "1 latched flush does not reach UsbCdc_Flush");
    CHECK(gRunTimeUsbSttings.wCirbuf.n == 0, "1 the queued line ending is dropped");
    CHECK(gUsbWriteDropBytes == 2, "1 the drop is counted in UsbWriteDropBytes");
    /* 2 */
    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);
    CHECK(!gRunTimeUsbSttings.dtrOpenEdge, "2 servicing the edge clears the latch");
    CHECK(gUsbReopenAborts == 1, "2 the edge is counted once in UsbReopenAborts");
    /* 3 */
    gRunTimeUsbSttings.wCirbuf.n = 5;
    r = SCPI_USB_Flush(&ctx);
    CHECK(r == SCPI_RES_OK && gFlushCalls == 1, "3 the next reply is flushed");
    CHECK(gRunTimeUsbSttings.wCirbuf.n == 5, "3 the next reply is not dropped");
    CHECK(gUsbWriteDropBytes == 2 && gUsbReopenAborts == 1, "3 nothing more is counted");
    /* 4 */
    gRunTimeUsbSttings.wCirbuf.n = 0;
    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);
    CHECK(gUsbReopenAborts == 1, "4 no latch: servicing counts nothing");
    r = SCPI_USB_Flush(&ctx);
    CHECK(gFlushCalls == 2 && gUsbWriteDropBytes == 2, "4 no latch: a plain flush");
    /* 5 */
    gRunTimeUsbSttings.dtrOpenEdge = true;
    r = SCPI_USB_Flush(&ctx);
    CHECK(r == SCPI_RES_OK && gFlushCalls == 2, "5 latched, empty queue: still no flush");
    CHECK(gUsbWriteDropBytes == 2, "5 latched, empty queue: nothing dropped");
    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);
    CHECK(!gRunTimeUsbSttings.dtrOpenEdge && gUsbReopenAborts == 1,
          "5 an edge that dropped nothing is not counted");
    CHECK(gMutexHeld == 0, "the mutex is always given back");
    printf("test_1385_reopen_flush: %d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""


def build_source(usb_src):
    code = usb_src.replace("\r\n", "\n")
    m = BODY_RE.search(code)
    if m is None:
        raise ValueError("gUsbReopenAbandonedEarly definition not found")
    parts = [PRELUDE, m.group(0) + "\n"]
    for decl, sig in SIGS:
        parts.append(decl + " " + function_body(code, sig) + "\n")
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


MUTANTS = [
    ("flush check removed",
     "    if (UsbCdc_ReopenAbandonInCommand()) {\n        return SCPI_RES_OK;\n    }\n\n", ""),
    ("flush check flushes anyway",
     "    if (UsbCdc_ReopenAbandonInCommand()) {\n        return SCPI_RES_OK;\n    }\n",
     "    if (UsbCdc_ReopenAbandonInCommand()) {\n        (void)UsbCdc_Flush(&gRunTimeUsbSttings);\n"
     "        return SCPI_RES_OK;\n    }\n"),
    ("edge service no longer clears the latch",
     "        client->dtrOpenEdge = false;\n        UsbCdc_ReopenRecover(client);\n",
     "        UsbCdc_ReopenRecover(client);\n"),
    ("drop not counted",
     "        gUsbWriteDropBytes += (uint64_t)(dropped ? inFlight : 0U) + (uint64_t)queued;\n",
     "        (void)inFlight;\n"),
    ("early drop not remembered",
     "    if (aborted || (dropped > 0)) {\n        gUsbReopenAbandonedEarly = true;\n    }\n", ""),
]


def mutate(src, old, new):
    s = src.replace("\r\n", "\n")
    if s.count(old) != 1:
        raise ValueError("mutant anchor found %d times: %r" % (s.count(old), old[:60]))
    return s.replace(old, new)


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
                print("mutant killed: %s" % name)
            else:
                print("mutant SURVIVED: %s" % name); bad += 1
        print("mutants: %d, %d failure(s)" % (len(MUTANTS), bad))
        return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
