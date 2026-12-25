#!/usr/bin/env python3
"""#1723: the USB staging copy must not run with interrupts masked.

UsbCdc_Wrapper_Write copied up to dmaWriteBufferSize bytes into the uncached
USB staging buffer inside taskENTER_CRITICAL, at about 22 ns per byte. In a
USB-only auto layout that buffer is nearly the whole coherent pool, and after a
host read pause one copy took 57 KB and 1.27 ms on the bench: the streaming
timer lost ticks outright and the EOS task and ADC scan missed periods. The critical
section only has to cover the claim decision, which the USB interrupt also
touches; the buffer itself is owned by wMutex, which every caller holds.

UsbCdc.c is not host-compilable, so this takes UsbCdc_Wrapper_Write out of it
verbatim and compiles it with critical sections that count their depth and a
memcpy that records the depth it ran at. It checks:
  - a write copies its bytes with no critical section held, after the claim
    (writeInProgress) was taken INSIDE one, and hands the driver the copy;
  - the claim decision still refuses, without copying, when a reopen is
    latched, a transfer handle is live, or writeInProgress is already set;
  - a refused driver call releases the claim;
  - the window the fix widens: a teardown (what DECONFIGURED/RESET/ERROR or
    the USB task's teardown do, without wMutex) landing mid-copy, then the
    driver refusing, leaves no claim, length or handle set, and the next
    write goes through;
  - length and buffer validation still refuse without copying.

Usage:  check_1723_usb_copy_unmasked.py <UsbCdc.c>
        check_1723_usb_copy_unmasked.py --self-test <UsbCdc.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

FUNC = re.compile(r'^int UsbCdc_Wrapper_Write\(uint8_t\* buf, uint32_t len\) \{.*?^\}\n',
                  re.M | re.S)

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define PB_PROFILE_COUNTERS 0
#define LOG_D(...) ((void)0)
#define LOG_E(...) ((void)0)
typedef int USB_DEVICE_CDC_RESULT;
typedef uintptr_t USB_DEVICE_CDC_TRANSFER_HANDLE;
#define USB_DEVICE_CDC_RESULT_OK 0
#define USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID ((USB_DEVICE_CDC_TRANSFER_HANDLE)-1)
#define USB_DEVICE_CDC_INDEX_0 0
#define USB_DEVICE_CDC_TRANSFER_FLAGS_DATA_COMPLETE 1
enum { USB_CDC_STATE_WAIT = 1, USB_CDC_STATE_PROCESS = 2 };
static struct {
    int state;
    volatile bool dtrOpenEdge;
    volatile bool writeInProgress;
    USB_DEVICE_CDC_TRANSFER_HANDLE writeTransferHandle;
    size_t writeBufferLength;
    uint8_t *dmaWriteBuffer;
    uint32_t dmaWriteBufferSize;
} gRunTimeUsbSttings;
/* Critical sections count their depth; the first exit records whether the
 * claim was already taken. */
static int depth, exits;
static bool claimAtFirstExit;
static void taskENTER_CRITICAL(void) { depth++; }
static void taskEXIT_CRITICAL(void) {
    if (exits++ == 0) claimAtFirstExit = gRunTimeUsbSttings.writeInProgress;
    depth--;
}
/* memcpy records the depth it ran at, and how many bytes it copied. */
static int copies, copyDepth = -1;
static size_t copied;
static void (*duringCopy)(void);  /* runs mid-copy: an interrupt or task landing */
static void *rec_memcpy(void *d, const void *s, size_t n) {
    copies++; copyDepth = depth; copied = n;
    if (duringCopy) duringCopy();
    unsigned char *dd = d; const unsigned char *ss = s;
    for (size_t i = 0; i < n; i++) dd[i] = ss[i];
    return d;
}
#define memcpy(d, s, n) rec_memcpy((d), (s), (n))
/* The driver: records what it was handed, returns `driverRc`. */
static int driverRc;
static int driverCalls;
static uint8_t driverSaw[64];
static uint32_t driverLen;
static USB_DEVICE_CDC_RESULT USB_DEVICE_CDC_Write(int idx, USB_DEVICE_CDC_TRANSFER_HANDLE *h,
                                                  const void *data, uint32_t n, int flags) {
    (void)idx; (void)flags;
    driverCalls++; driverLen = n;
    /* a plain loop: memcpy here would go through rec_memcpy and overwrite
     * the depth the function's own copy recorded */
    for (uint32_t i = 0; i < n && i < sizeof driverSaw; i++) driverSaw[i] = ((const uint8_t *)data)[i];
    if (driverRc == USB_DEVICE_CDC_RESULT_OK) *h = 42;
    return driverRc;
}
'''

MAIN = r'''
static uint8_t stage[64];
/* what DECONFIGURED/RESET/ERROR (USB interrupt) or the USB task's teardown
 * funnel does, none of them holding wMutex: drop the claim and the handle and
 * leave PROCESS. The driver then refuses the now-unconfigured instance. */
static void teardown(void) {
    gRunTimeUsbSttings.writeInProgress = false;
    gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    driverRc = 5;
}
static void reset(void) {
    memset(&gRunTimeUsbSttings, 0, sizeof gRunTimeUsbSttings);
    gRunTimeUsbSttings.state = USB_CDC_STATE_PROCESS;
    gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;
    gRunTimeUsbSttings.dmaWriteBuffer = stage;
    gRunTimeUsbSttings.dmaWriteBufferSize = sizeof stage;
    memset(stage, 0, sizeof stage);
    depth = 0; exits = 0; claimAtFirstExit = false;
    copies = 0; copyDepth = -1; copied = 0; duringCopy = NULL;
    driverRc = USB_DEVICE_CDC_RESULT_OK; driverCalls = 0; driverLen = 0;
}
static int refused(const char *why, int rc) {
    if (rc >= 0 && rc != 0) { printf("%s: returned %d, not a refusal\n", why, rc); return 1; }
    if (copies != 0) { printf("%s: copied %zu bytes anyway\n", why, copied); return 1; }
    if (driverCalls != 0) { printf("%s: called the driver anyway\n", why); return 1; }
    if (depth != 0) { printf("%s: left a critical section open\n", why); return 1; }
    return 0;
}
int main(void) {
    int bad = 0;
    uint8_t data[32];
    for (int i = 0; i < 32; i++) data[i] = (uint8_t)(0xA0 + i);

    /* the defect: a write copies with no critical section held */
    reset();
    int rc = UsbCdc_Wrapper_Write(data, sizeof data);
    if (rc != (int)sizeof data) { printf("write returned %d, not %d\n", rc, (int)sizeof data); bad = 1; }
    if (copies != 1 || copied != sizeof data) {
        printf("write copied %d time(s), %zu bytes\n", copies, copied); bad = 1;
    }
    if (copyDepth != 0) {
        printf("the staging copy ran inside a critical section (depth %d)\n", copyDepth); bad = 1;
    }
    if (!claimAtFirstExit) {
        printf("writeInProgress was not taken inside the critical section\n"); bad = 1;
    }
    if (gRunTimeUsbSttings.writeBufferLength != sizeof data) {
        printf("writeBufferLength %zu, not %zu\n", gRunTimeUsbSttings.writeBufferLength, sizeof data); bad = 1;
    }
    if (driverCalls != 1 || driverLen != sizeof data || memcmp(driverSaw, data, sizeof data) != 0) {
        printf("the driver was not handed the copied bytes\n"); bad = 1;
    }
    if (depth != 0) { printf("write left a critical section open\n"); bad = 1; }

    /* the claim decision still refuses, without copying */
    reset(); gRunTimeUsbSttings.dtrOpenEdge = true;
    rc = UsbCdc_Wrapper_Write(data, sizeof data);
    if (rc != 0) { printf("reopen latched: returned %d, not 0\n", rc); bad = 1; }
    bad |= refused("reopen latched", 0);
    reset(); gRunTimeUsbSttings.writeTransferHandle = 7;
    bad |= refused("transfer handle live", UsbCdc_Wrapper_Write(data, sizeof data));
    reset(); gRunTimeUsbSttings.writeInProgress = true;
    bad |= refused("writeInProgress already set", UsbCdc_Wrapper_Write(data, sizeof data));
    if (!gRunTimeUsbSttings.writeInProgress) { printf("a refused write cleared another's claim\n"); bad = 1; }

    /* validation still refuses */
    reset(); bad |= refused("zero length", UsbCdc_Wrapper_Write(data, 0));
    reset(); bad |= refused("longer than the buffer", UsbCdc_Wrapper_Write(data, sizeof stage + 1));
    reset(); bad |= refused("NULL buffer", UsbCdc_Wrapper_Write(NULL, 8));
    reset(); gRunTimeUsbSttings.state = USB_CDC_STATE_WAIT;
    bad |= refused("not in PROCESS", UsbCdc_Wrapper_Write(data, sizeof data));

    /* a refused driver call releases the claim */
    reset(); driverRc = 5;
    rc = UsbCdc_Wrapper_Write(data, sizeof data);
    if (rc >= 0) { printf("driver refusal: returned %d\n", rc); bad = 1; }
    if (gRunTimeUsbSttings.writeInProgress || gRunTimeUsbSttings.writeBufferLength != 0
        || gRunTimeUsbSttings.writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
        printf("driver refusal left the claim, length or handle set\n"); bad = 1;
    }
    if (depth != 0) { printf("driver refusal left a critical section open\n"); bad = 1; }

    /* the window the fix widens: a teardown lands mid-copy, the driver then
     * refuses, and the claim must not stay stuck -- the next write works */
    reset(); duringCopy = teardown;
    rc = UsbCdc_Wrapper_Write(data, sizeof data);
    if (rc >= 0) { printf("teardown mid-copy: returned %d, not a refusal\n", rc); bad = 1; }
    if (gRunTimeUsbSttings.writeInProgress || gRunTimeUsbSttings.writeBufferLength != 0
        || gRunTimeUsbSttings.writeTransferHandle != USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID) {
        printf("teardown mid-copy left the claim, length or handle set\n"); bad = 1;
    }
    if (depth != 0) { printf("teardown mid-copy left a critical section open\n"); bad = 1; }
    duringCopy = NULL; driverRc = USB_DEVICE_CDC_RESULT_OK; driverCalls = 0; copies = 0;
    rc = UsbCdc_Wrapper_Write(data, 8);
    if (rc != 8 || copies != 1 || driverCalls != 1 || !gRunTimeUsbSttings.writeInProgress) {
        printf("after a teardown mid-copy the next write did not go through (rc %d)\n", rc); bad = 1;
    }
    return bad;
}
'''

MUTANTS = (
    ('the copy back inside the critical section',
     '    taskEXIT_CRITICAL();\n\n    /* #1723: the copy runs OUTSIDE',
     '    memcpy(gRunTimeUsbSttings.dmaWriteBuffer, buf, (size_t)len);\n'
     '    taskEXIT_CRITICAL();\n\n    /* #1723: the copy runs OUTSIDE'),
    ('the claim taken after the critical section',
     '    gRunTimeUsbSttings.writeInProgress = true;\n'
     '    gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;\n\n'
     '    taskEXIT_CRITICAL();\n',
     '    gRunTimeUsbSttings.writeTransferHandle = USB_DEVICE_CDC_TRANSFER_HANDLE_INVALID;\n\n'
     '    taskEXIT_CRITICAL();\n    gRunTimeUsbSttings.writeInProgress = true;\n'),
    ('the one copy wrapped in its own critical section',
     '    memcpy(gRunTimeUsbSttings.dmaWriteBuffer, buf, (size_t)len);\n',
     '    taskENTER_CRITICAL();\n'
     '    memcpy(gRunTimeUsbSttings.dmaWriteBuffer, buf, (size_t)len);\n'
     '    taskEXIT_CRITICAL();\n'),
    ('no reopen-latch refusal', 'if (gRunTimeUsbSttings.dtrOpenEdge) {', 'if (0) {'),
    ('no pending-write refusal',
     '        gRunTimeUsbSttings.writeInProgress) {\n        taskEXIT_CRITICAL();',
     '        0) {\n        taskEXIT_CRITICAL();'),
    ('writeBufferLength not set', '    gRunTimeUsbSttings.writeBufferLength = len;\n', ''),
    ('bails after a claim lost mid-copy, leaving the length set',
     '    gRunTimeUsbSttings.writeBufferLength = len;\n',
     '    gRunTimeUsbSttings.writeBufferLength = len;\n'
     '    if (!gRunTimeUsbSttings.writeInProgress) return -1;\n'),
    ('a driver refusal keeps the claim',
     '        gRunTimeUsbSttings.writeInProgress = false;   /* #127: release claim */',
     '        ;'),
)


def check(src):
    """'' when every state behaves, else what went wrong."""
    funcs = FUNC.findall(src.replace('\r\n', '\n'))
    if len(funcs) != 1:
        return 'UsbCdc_Wrapper_Write() found %d times, not once' % len(funcs)
    return run_c(PRE + funcs[0] + MAIN)


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: the USB staging copy runs with no critical section held, '
                      'after a claim taken inside one'))
