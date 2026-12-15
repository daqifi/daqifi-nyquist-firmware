#!/usr/bin/env python3
"""#1479: an SD waiter accepts only its OWN operation's completion and result.

Before the fix the completion token (opCompleteSemaphore) and the result
(lastOperationSuccess) were shared by every operation. A finished operation is
idle before its waiter wakes, so another transport could arm in that gap; the
arm drained the token, and the first waiter then slept until the SECOND
operation completed and read the second operation's result. SD:DELete and
SD:SPACe? could report another command's outcome; SD:LISt? could wake on
another operation's completion.

The fix binds each waited operation to a ticket: the handler opens it under
the claim before it writes `mode`; the SD task publishes {generation, result}
into the waiting transport's slot before it gives the token (every give goes
through sd_OpSignalComplete / sd_OpSignalFailed); the wait accepts only a
record with its own generation and polls it every slice, so a drained token
cannot strand it; and TryClaim refuses while a ticket is unpublished, so no arm
can re-stamp the ticket between "idle" and "published".

This check compiles the REAL ticket code from sd_card_manager.c (statics,
sd_OpSlot, sd_OpPublishLocked, sd_OpSignalComplete, sd_OpSignalFailed,
sd_OpTicketCollect, both waits, OpTicketOpen, OpTicketAbandon, TryClaim,
ReleaseClaim, OpTicketCancel) against the REAL header types, with a simulated tick and token,
and runs:

  A   the issue's race: a TCP DELETE completes OK, a USB arm drains its token
      and its own DELETE fails, and the TCP waiter still gets OK -- at once,
      not after a timeout. A' is the same with the pumped (LIST) wait.
  B   a token drained WHILE the waiter blocks: it finds its record within a
      few slices.
  C   another operation's completion (a FORMAT, a WRITE) wakes the waiter but
      does not complete it, for both waits.
  D   the claim gate: refused while a ticket is pending, granted after it is
      published or abandoned.
  E   the ERROR state fails the pending ticket even when the shared result
      still says success.
  F   a timeout leaves the ticket pending; the handler's OpTicketCancel then
      releases it (the gate reopens), and that operation's late completion
      completes nothing.
  G   a previous record in the same slot does not complete a new ticket.
  H   the pumped wait pumps USB for a USB waiter and never for a TCP one.
  I   the generation skips 0 when it wraps.
  K   abandoning an OLD ticket does not cancel the pending one.
  N   (fw#1501 r2) a timed-out handler's teardown clears `mode` only for its
      own operation: not after that operation completed late and another one
      (with a ticket, or without one) was armed, and no claim is granted while
      the teardown runs -- even when the late completion lands inside it.
  P   source pins: the token is given only inside the two signal helpers;
      every signal names the operation of the state it is in (OPEN_FILE's
      DELETE path failures say DELETE); SD:LISt?, SD:DELete and SD:SPACe? open
      their ticket for their own mode and transport before writing `mode`,
      wait on it, act on the wait's own result, and tear a timeout down only
      through OpTicketCancel; neither wait abandons; GetLastOperationResult is
      gone.

What this does NOT prove: the race on hardware. It needs a USB and a TCP
client hitting the gap; the hardware companion is no-regression plus the
single-transport behaviour of the three commands.

Usage: check_1479_op_completion_bound.py [--self-test]
"""
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                          function_span)
from check_1474_mount_failure_reported import (   # noqa: E402
    Refused, read, enum_block, define, compile_run, SDMGR, SDMGR_H)

SCPI_SD = os.path.normpath(os.path.join(
    HERE, "..", "..", "firmware", "src", "services", "SCPI", "SCPIStorageSD.c"))

GIVE = "xSemaphoreGive(gSDCardData.opCompleteSemaphore)"

# Defined in this order in the scaffold (callees first).
FUNCS = ("sd_OpSlot", "sd_OpPublishLocked", "sd_OpLatchRunning",
         "sd_OpSignalComplete", "sd_OpSignalFailed", "sd_OpTicketCollect",
         "sd_card_manager_WaitForCompletionPumped",
         "sd_card_manager_WaitForCompletion",
         "sd_card_manager_OpTicketOpen", "sd_card_manager_OpTicketSpace",
         "sd_card_manager_OpTicketAbandon",
         "sd_card_manager_TryClaim", "sd_card_manager_ReleaseClaim",
         "sd_card_manager_OpTicketCancel")
STATICS = ("gSdOpTicketSeq", "gSdOpTicket", "gSdOpTicketMode",
           "gSdOpTicketPending", "gSdOpResult", "gSdOpRunGen")

SCAFFOLD = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t TickType_t;
typedef void *SemaphoreHandle_t;
#define portMAX_DELAY ((TickType_t)0xffffffffUL)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))     /* 1 kHz tick */
#define pdTRUE 1
#define pdFALSE 0
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define LOG_E(...) ((void)0)

%(mode_enum)s
%(target_enum)s
%(ticket_t)s
%(pump_slice)s
%(poll_slice)s

static struct {
    bool lastOperationSuccess;
    SemaphoreHandle_t opCompleteSemaphore;
    bool spaceResultValid;
    uint64_t spaceResultFreeBytes;
    uint64_t spaceResultTotalBytes;
} gSDCardData;

/* The world while a waiter blocks: a tick, a binary token, and one hook that
 * stands for every other task running during that block. */
static TickType_t gTick;
static bool gToken;
static int gPumps;
static void (*gHook)(void);
static TickType_t xTaskGetTickCount(void) { return gTick; }
static int xSemaphoreGive(SemaphoreHandle_t s) { (void)s; gToken = true; return pdTRUE; }
static int xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) {
    (void)s;
    if (!gToken && gHook != NULL) {
        void (*h)(void) = gHook;
        gHook = NULL;
        h();
    }
    if (gToken) {
        gToken = false;
        gTick += 1u;
        return pdTRUE;
    }
    gTick += t;
    return pdFALSE;
}
static bool UsbCdc_ReopenAbandonInCommand(void) { return false; }
static void UsbCdc_PumpWrite(void) { gPumps++; }

static volatile bool gSdScpiClaim;
static volatile bool gUsbReplyAbandoned;
static bool gBusy;
static bool sd_card_manager_IsBusyLocked(void) { return gBusy; }

sd_card_manager_op_ticket_t sd_card_manager_OpTicketOpen(
        sd_card_manager_reply_target_t waiter, sd_card_manager_mode_t mode);
void sd_card_manager_OpTicketAbandon(sd_card_manager_op_ticket_t ticket);

/* The settings a handler applies: only `mode` matters here. gApplied is the
 * manager's mode; gUpdates counts applies; gInUpdate runs inside an apply. */
typedef struct { sd_card_manager_mode_t mode; } sd_card_manager_settings_t;
static sd_card_manager_mode_t gApplied;
static int gUpdates;
static void (*gInUpdate)(void);
static bool sd_card_manager_UpdateSettings(sd_card_manager_settings_t *c) {
    gUpdates++;
    gApplied = c->mode;
    if (gInUpdate != NULL) {
        void (*h)(void) = gInUpdate;
        gInUpdate = NULL;
        h();
    }
    return true;
}

%(result_t)s
%(statics)s

%(funcs)s

/* ------------------------------------------------------------------------ */
static int gFails;
#define CHECK(id, cond) do {                                   \
        if (cond) { printf("ok   %%s\n", id); }                 \
        else { printf("FAIL %%s\n", id); gFails++; }           \
    } while (0)

static void reset(void) {
    gSdOpTicketSeq = 0u;
    gSdOpTicket.gen = 0u;
    gSdOpTicketMode = SD_CARD_MANAGER_MODE_NONE;
    gSdOpTicketPending = false;
    gSdOpRunGen = 0u;
    memset(gSdOpResult, 0, sizeof(gSdOpResult));
    gSDCardData.lastOperationSuccess = true;
    gSDCardData.spaceResultValid = false;
    gTick = 0u; gToken = false; gPumps = 0; gHook = NULL;
    gSdScpiClaim = false; gBusy = false;
    gApplied = SD_CARD_MANAGER_MODE_NONE; gUpdates = 0; gInUpdate = NULL;
}
/* finish(): the SD task ends the operation it is running. run(): it starts
 * the operation armed now (INIT latches the pending ticket), then ends it. */
static void finish(sd_card_manager_mode_t m, bool ok) {
    gSDCardData.lastOperationSuccess = ok;
    sd_OpSignalComplete(m);
}
static void complete(sd_card_manager_mode_t m, bool ok) {
    sd_OpLatchRunning();
    finish(m, ok);
}
static bool claim_then_release(void) {
    bool got = sd_card_manager_TryClaim();
    if (got) {
        sd_card_manager_ReleaseClaim();
    }
    return got;
}
/* A handler's arm: the claim, a ticket (or none), `mode` applied, claim
 * released -- what SD_ArmOrRefuse leaves. */
static bool arm(sd_card_manager_mode_t m, bool ticketed,
                sd_card_manager_op_ticket_t *t) {
    if (!sd_card_manager_TryClaim()) {
        return false;
    }
    if (ticketed) {
        *t = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, m);
    }
    sd_card_manager_settings_t s = { m };
    (void)sd_card_manager_UpdateSettings(&s);
    sd_card_manager_ReleaseClaim();
    return true;
}
static bool gClaimInTeardown;
static void late_publish_then_try_claim(void) {
    finish(SD_CARD_MANAGER_MODE_DELETE_FILE, true);   /* the operation, late */
    gClaimInTeardown = claim_then_release();          /* another handler */
}
static sd_card_manager_mode_t gHookMode;
static void hook_complete_then_drain(void) {
    complete(gHookMode, true);
    gToken = false;                 /* another transport's arm drains it */
}

typedef bool (*wait_fn)(sd_card_manager_op_ticket_t, uint32_t, bool *);

static void race(const char *tag, sd_card_manager_mode_t m, wait_fn wait) {
    char id[64];
    reset();
    sd_card_manager_op_ticket_t tcp = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, m);
    complete(m, true);
    snprintf(id, sizeof id, "%%s1 the finished op frees the claim", tag);
    CHECK(id, claim_then_release());
    gToken = false;                 /* the USB arm drains the TCP token */
    sd_card_manager_op_ticket_t usb = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, m);
    complete(m, false);
    bool ok = true;
    snprintf(id, sizeof id, "%%s2 the USB waiter gets its own failure", tag);
    CHECK(id, wait(usb, 1000u, &ok) && !ok);
    const TickType_t t0 = gTick;
    ok = false;
    const bool done = wait(tcp, 5000u, &ok);
    snprintf(id, sizeof id, "%%s3 the TCP waiter gets ITS OWN success", tag);
    CHECK(id, done && ok);
    snprintf(id, sizeof id, "%%s4 at once, not after a timeout", tag);
    CHECK(id, (TickType_t)(gTick - t0) < 100u);
}

int main(void) {
    bool ok;
    sd_card_manager_op_ticket_t a, b;
    sd_card_manager_settings_t cfg = { SD_CARD_MANAGER_MODE_NONE };

    race("A", SD_CARD_MANAGER_MODE_DELETE_FILE, sd_card_manager_WaitForCompletion);
    race("A'", SD_CARD_MANAGER_MODE_LIST_DIRECTORY, sd_card_manager_WaitForCompletionPumped);

    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_GET_SPACE);
    gHookMode = SD_CARD_MANAGER_MODE_GET_SPACE;
    gHook = hook_complete_then_drain;
    ok = false;
    CHECK("B1 a token drained mid-wait: the record is still found",
          sd_card_manager_WaitForCompletion(a, 5000u, &ok) && ok);
    CHECK("B2 within a few slices", gTick < 3u * SD_WAIT_POLL_SLICE_MS);

    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    complete(SD_CARD_MANAGER_MODE_FORMAT, true);
    CHECK("C1 a FORMAT's completion does not complete a DELETE wait",
          !sd_card_manager_WaitForCompletion(a, 50u, &ok));
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    complete(SD_CARD_MANAGER_MODE_WRITE, true);
    CHECK("C2 a WRITE's completion does not complete a LIST wait",
          !sd_card_manager_WaitForCompletionPumped(a, 50u, NULL));

    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    CHECK("D1 the claim is refused while a ticket is pending", !claim_then_release());
    complete(SD_CARD_MANAGER_MODE_LIST_DIRECTORY, true);
    CHECK("D2 granted once it is published", claim_then_release());
    b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    CHECK("D3 refused again for the next ticket", !claim_then_release());
    sd_card_manager_OpTicketAbandon(b);
    CHECK("D4 granted once it is abandoned", claim_then_release());

    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_GET_SPACE);
    gSDCardData.lastOperationSuccess = true;     /* stale: some earlier success */
    sd_OpLatchRunning();
    sd_OpSignalFailed();
    ok = true;
    CHECK("E1 ERROR fails the pending ticket, whatever the shared result says",
          sd_card_manager_WaitForCompletion(a, 100u, &ok) && !ok);

    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    sd_OpLatchRunning();                          /* the operation starts */
    CHECK("F1 a wait with no completion times out",
          !sd_card_manager_WaitForCompletion(a, 30u, &ok));
    CHECK("F2 the timeout leaves the ticket pending (claim refused)",
          !claim_then_release());
    {
        sd_card_manager_settings_t s = { SD_CARD_MANAGER_MODE_DELETE_FILE };
        sd_card_manager_OpTicketCancel(a, &s);
    }
    CHECK("F2b the handler's cancel releases it (claim granted)", claim_then_release());
    finish(SD_CARD_MANAGER_MODE_DELETE_FILE, true);    /* the late completion */
    b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    gToken = false;
    CHECK("F3 the late completion completes nothing",
          !sd_card_manager_WaitForCompletion(b, 30u, &ok));

    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    complete(SD_CARD_MANAGER_MODE_LIST_DIRECTORY, true);
    (void)sd_card_manager_WaitForCompletionPumped(a, 100u, NULL);
    b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    gToken = false;
    CHECK("G1 the slot's previous record does not complete a new ticket",
          !sd_card_manager_WaitForCompletionPumped(b, 30u, NULL));

    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    (void)sd_card_manager_WaitForCompletionPumped(a, 20u, NULL);
    CHECK("H1 a USB waiter pumps", gPumps > 0);
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    (void)sd_card_manager_WaitForCompletionPumped(a, 20u, NULL);
    CHECK("H2 a TCP waiter never pumps USB", gPumps == 0);

    reset();
    gSdOpTicketSeq = UINT32_MAX;
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    CHECK("I1 the generation skips 0 on wrap", a.gen != 0u);

    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    sd_card_manager_OpTicketAbandon(a);
    b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_DELETE_FILE);
    sd_card_manager_OpTicketAbandon(a);
    CHECK("K1 abandoning an old ticket leaves the pending one", !claim_then_release());
    (void)b;

    /* L: fw#1501 r1 HIGH. An operation outlives its waiter (abandoned),
     * finishes, and is preempted before it signals; a new handler claims,
     * opens a SAME-mode ticket and arms. The old completion must not land in
     * the new ticket; the new operation's own completion must. */
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    sd_OpLatchRunning();
    (void)sd_card_manager_WaitForCompletion(a, 30u, &ok);       /* times out */
    sd_card_manager_OpTicketCancel(a, &cfg);                    /* releases a */
    b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_DELETE_FILE);
    finish(SD_CARD_MANAGER_MODE_DELETE_FILE, true);              /* a, late */
    gToken = false;
    CHECK("L1 a late same-mode completion does not complete a newer ticket",
          !sd_card_manager_WaitForCompletion(b, 30u, &ok));
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    sd_OpLatchRunning();
    (void)sd_card_manager_WaitForCompletion(a, 30u, &ok);
    sd_card_manager_OpTicketCancel(a, &cfg);
    b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_DELETE_FILE);
    finish(SD_CARD_MANAGER_MODE_DELETE_FILE, true);              /* a, late */
    CHECK("L2 ... and leaves it pending (claim refused)", !claim_then_release());
    complete(SD_CARD_MANAGER_MODE_DELETE_FILE, false);           /* b's own */
    ok = true;
    CHECK("L3 the newer ticket then gets its OWN result",
          sd_card_manager_WaitForCompletion(b, 100u, &ok) && !ok);
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_GET_SPACE);
    sd_OpLatchRunning();
    (void)sd_card_manager_WaitForCompletion(a, 30u, &ok);
    sd_card_manager_OpTicketCancel(a, &cfg);
    b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_GET_SPACE);
    sd_OpSignalFailed();                                         /* a's ERROR, late */
    CHECK("L4 a late ERROR does not fail a newer ticket", !claim_then_release());

    /* S: fw#1501 r1 MED. SPACe? reads the counts its own query published, not
     * the shared cache another operation can clear before the waiter runs. */
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_GET_SPACE);
    gSDCardData.spaceResultValid = true;
    gSDCardData.spaceResultFreeBytes = 1000u;
    gSDCardData.spaceResultTotalBytes = 8000u;
    complete(SD_CARD_MANAGER_MODE_GET_SPACE, true);
    gSDCardData.spaceResultValid = false;          /* CURRENT_DRIVE clears it */
    gSDCardData.spaceResultFreeBytes = 0u;
    gSDCardData.spaceResultTotalBytes = 0u;
    {
        uint64_t fb = 0u, tb = 0u;
        CHECK("S1 the query's own counts survive a cleared cache",
              sd_card_manager_WaitForCompletion(a, 100u, &ok) && ok &&
              sd_card_manager_OpTicketSpace(a, &fb, &tb) &&
              fb == 1000u && tb == 8000u);
        b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_GET_SPACE);
        CHECK("S2 a newer ticket does not read the older counts",
              !sd_card_manager_OpTicketSpace(b, &fb, &tb));
    }
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_GET_SPACE);
    gSDCardData.spaceResultValid = false;          /* the query failed */
    complete(SD_CARD_MANAGER_MODE_GET_SPACE, false);
    {
        uint64_t fb = 0u, tb = 0u;
        CHECK("S3 a failed query publishes no counts",
              !sd_card_manager_OpTicketSpace(a, &fb, &tb));
    }
    reset();
    b = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_GET_SPACE);
    gSDCardData.spaceResultValid = true;           /* an earlier SPACe?, same slot */
    complete(SD_CARD_MANAGER_MODE_GET_SPACE, true);
    (void)sd_card_manager_WaitForCompletion(b, 100u, &ok);
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_USB, SD_CARD_MANAGER_MODE_DELETE_FILE);
    complete(SD_CARD_MANAGER_MODE_DELETE_FILE, true);
    {
        uint64_t fb = 0u, tb = 0u;
        CHECK("S4 a non-SPACe? record carries no counts",
              !sd_card_manager_OpTicketSpace(a, &fb, &tb));
    }

    /* N: fw#1501 r2 HIGH. A handler's wait timed out; before its teardown
     * runs, the operation completes late and another handler arms. */
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_DELETE_FILE);
    sd_OpLatchRunning();
    (void)sd_card_manager_WaitForCompletion(a, 30u, &ok);
    finish(SD_CARD_MANAGER_MODE_DELETE_FILE, true);              /* a, late */
    CHECK("N1 another handler arms a ticketed DELete",
          arm(SD_CARD_MANAGER_MODE_DELETE_FILE, true, &b));
    gUpdates = 0;
    cfg.mode = SD_CARD_MANAGER_MODE_DELETE_FILE;
    sd_card_manager_OpTicketCancel(a, &cfg);
    CHECK("N2 ... the old handler's cancel leaves it armed and pending",
          gUpdates == 0 && gApplied == SD_CARD_MANAGER_MODE_DELETE_FILE &&
          !claim_then_release());
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_GET_SPACE);
    sd_OpLatchRunning();
    (void)sd_card_manager_WaitForCompletion(a, 30u, &ok);
    finish(SD_CARD_MANAGER_MODE_GET_SPACE, true);                /* a, late */
    CHECK("N3 another handler arms an operation with no ticket",
          arm(SD_CARD_MANAGER_MODE_FORMAT, false, &b));
    gUpdates = 0;
    sd_card_manager_OpTicketCancel(a, &cfg);
    CHECK("N4 ... the old handler's cancel does not clear it",
          gUpdates == 0 && gApplied == SD_CARD_MANAGER_MODE_FORMAT);
    reset();
    a = sd_card_manager_OpTicketOpen(SD_CARD_REPLY_WIFI_TCP, SD_CARD_MANAGER_MODE_DELETE_FILE);
    sd_OpLatchRunning();
    gApplied = SD_CARD_MANAGER_MODE_DELETE_FILE;
    (void)sd_card_manager_WaitForCompletion(a, 30u, &ok);
    gInUpdate = late_publish_then_try_claim;
    gClaimInTeardown = true;
    cfg.mode = SD_CARD_MANAGER_MODE_DELETE_FILE;
    sd_card_manager_OpTicketCancel(a, &cfg);
    CHECK("N5 a still-pending operation's cancel clears `mode`",
          gUpdates == 1 && gApplied == SD_CARD_MANAGER_MODE_NONE &&
          cfg.mode == SD_CARD_MANAGER_MODE_NONE);
    CHECK("N6 no claim is granted while the teardown runs, even after the "
          "late completion lands in it", !gClaimInTeardown);
    CHECK("N7 the cancel then frees the claim and the ticket", claim_then_release());

    return gFails ? 1 : 0;
}
"""


def fn_def(code, name):
    """The whole definition of `name` (from the start of its head line)."""
    span = function_span(code, name)
    if span is None:
        raise Refused("no definition of %s" % name)
    m = re.search(r"\b%s\s*\([^;{]*\)\s*\{" % re.escape(name), code)
    lo = code.rfind("\n", 0, m.start()) + 1
    return code[lo:span[1] + 1]


def typedef_struct(code, name, path):
    m = re.search(r"typedef\s+struct\s*\{[^}]*\}\s*%s\s*;" % re.escape(name), code)
    if not m:
        raise Refused("no typedef struct %s in %s" % (name, path))
    return m.group(0)


def static_decl(code, name):
    m = re.search(r"^static\b[^;\n]*\b%s\b[^;\n]*;" % re.escape(name), code, re.M)
    if not m:
        raise Refused("no file-scope static %s" % name)
    return m.group(0)


EXPECTED = {
    "LIST_DIR": "SD_CARD_MANAGER_MODE_LIST_DIRECTORY",
    "DELETE_FILE": "SD_CARD_MANAGER_MODE_DELETE_FILE",
    "GET_SPACE": "SD_CARD_MANAGER_MODE_GET_SPACE",
    "FORMAT": "SD_CARD_MANAGER_MODE_FORMAT",
    "COMPUTE_CRC": "SD_CARD_MANAGER_MODE_COMPUTE_CRC",
    "WRITE_TO_FILE": "SD_CARD_MANAGER_MODE_WRITE",
}
WAITED = ("SD_CARD_MANAGER_MODE_LIST_DIRECTORY", "SD_CARD_MANAGER_MODE_DELETE_FILE",
          "SD_CARD_MANAGER_MODE_GET_SPACE")


def block_headers(code, pos):
    """Headers (the text before each `{`) of every block enclosing `pos`,
    innermost first."""
    heads, depth, i = [], 0, pos
    while i > 0:
        i -= 1
        c = code[i]
        if c == "}":
            depth += 1
        elif c == "{":
            if depth:
                depth -= 1
            else:
                j = max(code.rfind(";", 0, i), code.rfind("}", 0, i),
                        code.rfind("{", 0, i))
                heads.append(code[j + 1:i])
    return heads


def mgr_pins(mgr):
    probs = []
    helpers = [function_span(mgr, n) for n in ("sd_OpSignalComplete",
                                               "sd_OpSignalFailed")]
    if None in helpers:
        return ["the signal helpers are not both defined"]
    gives = [m.start() for m in re.finditer(re.escape(GIVE), mgr)]
    inside = [g for g in gives if any(lo <= g <= hi for lo, hi in helpers)]
    if len(gives) != 2 or len(inside) != 2:
        probs.append("the completion token must be given only inside the two "
                     "signal helpers, once each (found %d give(s), %d inside)"
                     % (len(gives), len(inside)))
    seen = set()
    for m in re.finditer(r"\bsd_OpSignal(Complete|Failed)\s*\(([^)]*)\)\s*;", mgr):
        line = mgr.count("\n", 0, m.start()) + 1
        cases = list(re.finditer(r"case\s+SD_CARD_MANAGER_PROCESS_STATE_([A-Z_]+)\s*:",
                                 mgr[:m.start()]))
        state = cases[-1].group(1) if cases else None
        if m.group(1) == "Failed":
            if state != "ERROR":
                probs.append("sd_OpSignalFailed outside the ERROR state "
                             "(line %d, state %s)" % (line, state))
            continue
        arg = m.group(2).strip()
        if state == "OPEN_FILE":
            in_delete = any("mode == SD_CARD_MANAGER_MODE_DELETE_FILE" in h
                            for h in block_headers(mgr, m.start()))
            want = ("SD_CARD_MANAGER_MODE_DELETE_FILE" if in_delete
                    else "SD_CARD_MANAGER_MODE_WRITE")
        else:
            want = EXPECTED.get(state)
        if want is None:
            probs.append("sd_OpSignalComplete in unmapped state %s (line %d)"
                         % (state, line))
        elif arg != want:
            probs.append("state %s signals %s, not %s (line %d)"
                         % (state, arg, want, line))
        seen.add(arg)
    for w in WAITED:
        if w not in seen:
            probs.append("no completion signal for the waited mode %s" % w)
    init = re.search(r"case\s+SD_CARD_MANAGER_PROCESS_STATE_INIT\s*:", mgr)
    nxt = init and re.search(r"case\s+SD_CARD_MANAGER_PROCESS_STATE_\w+\s*:",
                             mgr[init.end():])
    body = mgr[init.end():init.end() + nxt.start()] if nxt else ""
    m_lat = re.search(r"mode\s*!=\s*SD_CARD_MANAGER_MODE_NONE\s*\)\s*\{\s*"
                      r"sd_OpLatchRunning\s*\(\s*\)\s*;", body)
    if not m_lat or len(re.findall(r"\bsd_OpLatchRunning\s*\(\s*\)\s*;", mgr)) != 1:
        probs.append("INIT must latch the running ticket (sd_OpLatchRunning) "
                     "first thing when it starts an operation, and nowhere else")
    if not re.search(r"got\s*=\s*!\s*gSdScpiClaim\s*&&\s*!\s*gSdOpTicketPending\s*&&"
                      r"\s*!\s*sd_card_manager_IsBusyLocked\s*\(\s*\)\s*;", mgr):
        probs.append("TryClaim does not refuse while a ticket is pending")
    for w in ("sd_card_manager_WaitForCompletion",
              "sd_card_manager_WaitForCompletionPumped"):
        sp = function_span(mgr, w)
        if sp is None or "OpTicketAbandon" in mgr[sp[0]:sp[1]]:
            probs.append("%s must leave a timed-out ticket pending for the "
                         "caller's OpTicketCancel (fw#1501 r2)" % w)
    return probs


HANDLERS = (
    ("SCPI_StorageSDListDir", "LIST_DIRECTORY",
     "sd_card_manager_WaitForCompletionPumped", None),
    ("SCPI_StorageSDDelete", "DELETE_FILE",
     "sd_card_manager_WaitForCompletion", "deleted"),
    ("SCPI_StorageSDSpaceGet", "GET_SPACE",
     "sd_card_manager_WaitForCompletion", "queried"),
)


def scpi_pins(scpi):
    probs = []
    w = function_span(scpi, "SD_WaiterOf")
    if w is None or not re.search(
            r"return\s+wifi_tcp_server_ContextIsTcp\s*\(\s*context\s*\)\s*\?\s*"
            r"SD_CARD_REPLY_WIFI_TCP\s*:\s*SD_CARD_REPLY_USB\s*;", scpi[w[0]:w[1]]):
        probs.append("SD_WaiterOf must map a TCP context to the TCP slot, "
                     "anything else to USB")
    for fn, mode, wait, out in HANDLERS:
        span = function_span(scpi, fn)
        if span is None:
            probs.append("no definition of %s" % fn)
            continue
        body = scpi[span[0]:span[1]]
        opens = list(re.finditer(
            r"\bsd_card_manager_OpTicketOpen\s*\(\s*SD_WaiterOf\s*\(\s*context\s*\)\s*,"
            r"\s*SD_CARD_MANAGER_MODE_%s\s*\)" % mode, body))
        anyopen = len(re.findall(r"\bsd_card_manager_OpTicketOpen\s*\(", body))
        wmode = list(re.finditer(r"pSDCardRuntimeConfig->mode\s*=\s*"
                                 r"SD_CARD_MANAGER_MODE_%s\s*;" % mode, body))
        if len(opens) != 1 or anyopen != 1:
            probs.append("%s: one OpTicketOpen(SD_WaiterOf(context), MODE_%s) "
                         "expected (found %d of %d)" % (fn, mode, len(opens), anyopen))
        elif len(wmode) != 1 or opens[0].start() > wmode[0].start():
            probs.append("%s: the ticket must be opened before `mode` is "
                         "written" % fn)
        arg = r"&\s*%s" % out if out else "NULL"
        if len(re.findall(r"\b%s\s*\(\s*ticket\s*,\s*\w+\s*,\s*%s\s*\)" % (wait, arg),
                          body)) != 1:
            probs.append("%s: must wait once with %s(ticket, ..., %s)"
                         % (fn, wait, "&" + out if out else "NULL"))
        if out and not re.search(r"if\s*\(\s*!\s*%s\s*\)" % out, body):
            probs.append("%s: must act on the wait's own result `%s`" % (fn, out))
        tmo = re.search(r"if\s*\(\s*!\s*%s\s*\(\s*ticket\s*,[^;{]*\)\s*\)\s*\{"
                        r"[^}]*\}" % wait, body)
        if (tmo is None or len(re.findall(
                r"\bsd_card_manager_OpTicketCancel\s*\(\s*ticket\s*,\s*"
                r"pSDCardRuntimeConfig\s*\)\s*;", tmo.group(0))) != 1
                or len(re.findall(r"\bsd_card_manager_OpTicketCancel\s*\(", body)) != 1
                or re.search(r"->mode\s*=\s*SD_CARD_MANAGER_MODE_NONE|"
                             r"\bsd_card_manager_UpdateSettings\s*\(", body)):
            probs.append("%s: a timeout must tear down only through "
                         "OpTicketCancel(ticket, pSDCardRuntimeConfig), once, in "
                         "the wait's failure branch (fw#1501 r2)" % fn)
    sp = function_span(scpi, "SCPI_StorageSDSpaceGet")
    if sp is not None:
        body = scpi[sp[0]:sp[1]]
        if (len(re.findall(r"\bsd_card_manager_OpTicketSpace\s*\(\s*ticket\s*,", body)) != 1
                or "GetSpaceInfo" in body):
            probs.append("SCPI_StorageSDSpaceGet: must read its counts once from "
                         "its own ticket (OpTicketSpace), not the shared cache")
    return probs


def build(mgr_text, hdr_text, scpi_text):
    mgr = strip_comments(mgr_text)
    hdr = strip_comments(hdr_text)
    scpi = strip_comments(scpi_text)
    probs = mgr_pins(mgr) + scpi_pins(scpi)
    for t in (mgr_text, hdr_text, scpi_text):
        if "GetLastOperationResult" in strip_comments(t):
            probs.append("GetLastOperationResult (the unbound result) is back")
    c = SCAFFOLD % dict(
        mode_enum=enum_block(hdr, "sd_card_manager_mode_t", SDMGR_H),
        target_enum=enum_block(hdr, "sd_card_manager_reply_target_t", SDMGR_H),
        ticket_t=typedef_struct(hdr, "sd_card_manager_op_ticket_t", SDMGR_H),
        pump_slice=define(mgr, "SD_WAIT_PUMP_SLICE_MS", SDMGR),
        poll_slice=define(mgr, "SD_WAIT_POLL_SLICE_MS", SDMGR),
        result_t=typedef_struct(mgr, "sd_op_result_t", SDMGR),
        statics="\n".join(static_decl(mgr, n) for n in STATICS),
        funcs="\n\n".join(fn_def(mgr, n) for n in FUNCS))
    return c, probs


def check(texts, workdir):
    """-> (ok, output). Refused propagates."""
    c, probs = build(*texts)
    rc, out = compile_run(c, workdir, "check1479")
    for p in probs:
        out += "FAIL P %s\n" % p
    if not probs:
        out += "ok   P source pins\n"
    return rc == 0 and not probs, out


def sources():
    return [read(p) for p in (SDMGR, SDMGR_H, SCPI_SD)]


# (label, source index, old, new): each breaks ONE guarded property.
MUTANTS = (
    ("collect ignores the generation", 0,
     "    if (ticket.gen != 0u && r->gen == ticket.gen) {",
     "    if (ticket.gen != 0u && r->gen != 0u) {"),
    ("publish ignores which operation completed", 0,
     "    if (gSdOpTicketPending && gSdOpTicket.gen == gSdOpRunGen &&\n"
     "            gSdOpTicketMode == completed) {",
     "    if (gSdOpTicketPending && gSdOpTicket.gen == gSdOpRunGen) {"),
    ("publish ignores which ticket the operation started under", 0,
     "    if (gSdOpTicketPending && gSdOpTicket.gen == gSdOpRunGen &&\n"
     "            gSdOpTicketMode == completed) {",
     "    if (gSdOpTicketPending && gSdOpTicketMode == completed) {"),
    ("ERROR fails whichever ticket is pending", 0,
     "    if (gSdOpTicketPending && gSdOpTicket.gen == gSdOpRunGen) {\n"
     "        sd_OpPublishLocked(false);",
     "    if (gSdOpTicketPending) {\n        sd_OpPublishLocked(false);"),
    ("INIT does not latch the running ticket", 0,
     "                sd_OpLatchRunning();   /* #1479: the operation starts here */\n",
     ""),
    ("SPACe? counts are not published with the result", 0,
     "        r->spaceValid = gSDCardData.spaceResultValid;",
     "        r->spaceValid = false;"),
    ("a non-SPACe? publish keeps the old counts", 0,
     "    } else {\n        r->spaceValid = false;\n    }",
     "    }"),
    ("OpTicketSpace ignores the generation", 0,
     "    if (ticket.gen != 0u && r->gen == ticket.gen && r->spaceValid) {",
     "    if (r->spaceValid) {"),
    ("SPACe? reads the shared cache again", 2,
     "    if (!sd_card_manager_OpTicketSpace(ticket, &freeBytes, &totalBytes)) {",
     "    if (!sd_card_manager_GetSpaceInfo(&freeBytes, &totalBytes)) {"),
    ("one slot for both transports", 0,
     "    return (waiter == SD_CARD_REPLY_WIFI_TCP) ? 1u : 0u;",
     "    return 0u;"),
    ("the claim gate is dropped", 0,
     "    got = !gSdScpiClaim && !gSdOpTicketPending && !sd_card_manager_IsBusyLocked();",
     "    got = !gSdScpiClaim && !sd_card_manager_IsBusyLocked();"),
    ("ERROR publishes the shared (stale) result", 0,
     "        sd_OpPublishLocked(false);",
     "        sd_OpPublishLocked(gSDCardData.lastOperationSuccess);"),
    ("publish leaves the ticket pending", 0,
     "    r->gen = gSdOpTicket.gen;\n    gSdOpTicketPending = false;",
     "    r->gen = gSdOpTicket.gen;"),
    ("the plain wait returns on any token (main's behaviour)", 0,
     "        (void)xSemaphoreTake(gSDCardData.opCompleteSemaphore, slice);\n    }\n"
     "    /* fw#1501 r2: the ticket stays pending -- see the pumped wait. */",
     "        if (xSemaphoreTake(gSDCardData.opCompleteSemaphore, slice) == pdTRUE) {\n"
     "            return true;\n        }\n    }\n"
     "    /* fw#1501 r2: the ticket stays pending -- see the pumped wait. */"),
    ("the pumped wait returns on any token", 0,
     "        (void)xSemaphoreTake(gSDCardData.opCompleteSemaphore, slice);\n"
     "        if (pump && UsbCdc_ReopenAbandonInCommand()) {",
     "        if (xSemaphoreTake(gSDCardData.opCompleteSemaphore, slice) == pdTRUE) {\n"
     "            return true;\n        }\n"
     "        if (pump && UsbCdc_ReopenAbandonInCommand()) {"),
    ("a plain-wait timeout abandons the ticket itself (r1)", 0,
     "    /* fw#1501 r2: the ticket stays pending -- see the pumped wait. */\n",
     "    sd_card_manager_OpTicketAbandon(ticket);\n"),
    ("cancel ignores which ticket is pending", 0,
     "    ours = !gSdScpiClaim && gSdOpTicketPending\n"
     "           && gSdOpTicket.gen == ticket.gen;",
     "    ours = !gSdScpiClaim && gSdOpTicketPending;"),
    ("cancel ignores whether the ticket is still pending", 0,
     "    ours = !gSdScpiClaim && gSdOpTicketPending\n"
     "           && gSdOpTicket.gen == ticket.gen;",
     "    ours = !gSdScpiClaim && gSdOpTicket.gen == ticket.gen;"),
    ("cancel does not hold the claim across the teardown", 0,
     "    if (ours) {\n        gSdScpiClaim = true;\n    }\n", ""),
    ("cancel does not release the claim", 0,
     "    if (ours) {\n        sd_card_manager_ReleaseClaim();\n    }\n", ""),
    ("cancel does not abandon the ticket", 0,
     "    sd_card_manager_OpTicketAbandon(ticket);\n    if (ours) {\n"
     "        sd_card_manager_ReleaseClaim();",
     "    if (ours) {\n        sd_card_manager_ReleaseClaim();"),
    ("cancel does not clear mode", 0,
     "        cfg->mode = SD_CARD_MANAGER_MODE_NONE;\n        (void)sd_card_manager_UpdateSettings(cfg);",
     "        (void)sd_card_manager_UpdateSettings(cfg);"),
    ("DELete's timeout clears mode directly again", 2,
     "        sd_card_manager_OpTicketCancel(ticket, pSDCardRuntimeConfig);  /* fw#1501 r2 */\n"
     "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n        result = SCPI_RES_ERR;\n"
     "        goto __exit_point;\n    }\n\n    // Check if THIS delete",
     "        pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "        sd_card_manager_UpdateSettings(pSDCardRuntimeConfig);\n"
     "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n        result = SCPI_RES_ERR;\n"
     "        goto __exit_point;\n    }\n\n    // Check if THIS delete"),
    ("LISt?'s timeout skips the cancel", 2,
     "        sd_card_manager_OpTicketCancel(ticket, pSDCardRuntimeConfig);\n", ""),
    ("abandon ignores the generation", 0,
     "    if (gSdOpTicketPending && gSdOpTicket.gen == ticket.gen) {",
     "    if (gSdOpTicketPending) {"),
    ("the generation can be 0 after a wrap", 0,
     "    if (gSdOpTicketSeq == 0u) {\n        gSdOpTicketSeq = 1u;",
     "    if (0) {\n        gSdOpTicketSeq = 1u;"),
    ("open does not mark the ticket pending", 0,
     "    gSdOpTicketMode = mode;\n    gSdOpTicketPending = true;",
     "    gSdOpTicketMode = mode;"),
    ("the pumped wait pumps for a TCP waiter", 0,
     "    const bool toUsb = (ticket.waiter != SD_CARD_REPLY_WIFI_TCP);",
     "    const bool toUsb = true;"),
    ("LIST_DIR signals the wrong operation", 0,
     "            sd_OpSignalComplete(SD_CARD_MANAGER_MODE_LIST_DIRECTORY);",
     "            sd_OpSignalComplete(SD_CARD_MANAGER_MODE_WRITE);"),
    ("DELETE_FILE gives the token bare", 0,
     "            sd_OpSignalComplete(SD_CARD_MANAGER_MODE_DELETE_FILE);\n        }\n            break;",
     "            xSemaphoreGive(gSDCardData.opCompleteSemaphore);\n        }\n            break;"),
    ("DELete opens its ticket after writing mode", 2,
     "    const sd_card_manager_op_ticket_t ticket = sd_card_manager_OpTicketOpen(\n"
     "            SD_WaiterOf(context), SD_CARD_MANAGER_MODE_DELETE_FILE);\n"
     "    // Set mode to DELETE and trigger the operation\n"
     "    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_DELETE_FILE;  /* #829: LAST write */\n",
     "    // Set mode to DELETE and trigger the operation\n"
     "    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_DELETE_FILE;  /* #829: LAST write */\n"
     "    const sd_card_manager_op_ticket_t ticket = sd_card_manager_OpTicketOpen(\n"
     "            SD_WaiterOf(context), SD_CARD_MANAGER_MODE_DELETE_FILE);\n"),
    ("SPACe? ignores its own result", 2,
     "    if (!queried) {", "    if (0) {"),
    ("every waiter is filed under USB", 2,
     "    return wifi_tcp_server_ContextIsTcp(context) ? SD_CARD_REPLY_WIFI_TCP\n"
     "                                                 : SD_CARD_REPLY_USB;",
     "    return SD_CARD_REPLY_USB;"),
)


def self_test():
    base = sources()
    work = tempfile.mkdtemp(prefix="check1479_")
    fails = []
    try:
        ok, out = check(base, work)
        print("baseline (the real sources): %s" % ("ok" if ok else "FAIL"))
        if not ok:
            print(out)
            fails.append("baseline")
        for label, idx, old, new in MUTANTS:
            texts = list(base)
            if texts[idx].count(old) != 1:
                print("FAIL mutant %r: anchor not unique or absent (%d)"
                      % (label, texts[idx].count(old)))
                fails.append(label)
                continue
            texts[idx] = texts[idx].replace(old, new)
            try:
                mok, mout = check(texts, work)
            except Refused as exc:
                mok, mout = False, "refused: %s" % exc
            why = next((ln for ln in mout.splitlines()
                        if ln.startswith(("FAIL", "refused"))), "")
            print("%s mutant reported: %s  [%s]" % (
                "ok  " if not mok else "FAIL", label, why.strip()))
            if mok:
                fails.append(label)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("self-test: %d failure(s)" % len(fails))
    return 1 if fails else 0


def main(argv):
    if "--self-test" in argv[1:]:
        return self_test()
    work = tempfile.mkdtemp(prefix="check1479_")
    try:
        ok, out = check(sources(), work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    sys.stdout.write(out)
    print("check_1479: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
