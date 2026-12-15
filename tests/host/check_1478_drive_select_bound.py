#!/usr/bin/env python3
"""#1478: a drive select that keeps failing gives the armed operation up.

A failed SYS_FS_CurrentDriveSet goes ERROR -> UNMOUNT -> INIT, and INIT
re-mounts for any mode still set, zeroing mountRetryCount on the way. A drive
select that kept failing therefore re-mounted forever for every mode but a GET
(#1474 terminates a GET there): nothing in the cycle bounded it.

The fix counts CONSECUTIVE failed drive selects in a counter INIT does not
touch (sd_SelectDrive keeps it: a failure adds one, saturating; a success
zeroes it), and at SD_DRIVE_SELECT_MAX_FAILURES gives up the way MOUNT_DISK
gives up after its retries: a logging WRITE disables SD and releases the
streaming interface, every mode is disarmed, and the count restarts.

There is no bench trigger and no SCPI hook for a failed drive select, so this
check is the guard. It compiles the REAL sd_SelectDrive, sd_DriveSelectStep,
sd_get_fail_before_open and the REAL failure arm (the block enclosing the
"Error Setting SD Card drive" log line) against the REAL enums, with a stub
SYS_FS_CurrentDriveSet, and runs them:

  S   sd_DriveSelectStep: RETRY below the limit, GIVE_UP at and above it, and
      the limit is SD_MOUNT_MAX_RETRIES.
  C   sd_SelectDrive: a failure adds one and saturates at UINT8_MAX; a success
      zeroes the count.
  B   for EVERY mode but NONE and READ: the first LIMIT-1 failed selects keep
      the mode (the retry) and SD enabled; failure number LIMIT disarms it,
      zeroes the count and fails the result; only WRITE disables SD and
      releases streaming.
  R   recovery after a give-up: the next armed command gets a whole budget
      (its first failure keeps the mode), and a later success zeroes the count.
  T   a success between failures restarts the count: LIMIT-1 failures, one
      success, LIMIT-1 failures never give up.
  G   a GET is still terminated at its FIRST failed select (#1474), and at the
      limit it is terminated exactly once.
  P   source pins: CURRENT_DRIVE begins `if (!sd_SelectDrive())`,
      SYS_FS_CurrentDriveSet is called only inside sd_SelectDrive, and the
      count is written only by sd_SelectDrive and the give-up -- so INIT
      cannot reset it and re-open the unbounded cycle.

What this does NOT prove: that the bound is reached on hardware. No bench
trigger exists; the hardware companion is no-regression only.

Usage: check_1478_drive_select_bound.py [--self-test]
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
    Refused, read, enum_block, define, enclosing_block, helper_def,
    compile_run, SDMGR, SDMGR_H, FRAME_H)

ANCHOR = '"[%s:%d]Error Setting SD Card drive"'
COUNTER = "driveSelectFailures"

SCAFFOLD = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

%(mode_enum)s
%(target_enum)s
%(end_enum)s
%(state_enum)s
%(mass)s
%(maxr)s
%(maxd)s
%(step_enum)s

#define LOG_E(...) ((void)0)
#define SD_CARD_MANAGER_DISK_MOUNT_NAME "/mnt/myDrive1"
typedef enum { SYS_FS_RES_SUCCESS = 0, SYS_FS_RES_FAILURE = -1 } SYS_FS_RESULT;
static bool gDriveOk;
static int gSelects;
static SYS_FS_RESULT SYS_FS_CurrentDriveSet(const char *p) {
    (void)p; gSelects++; return gDriveOk ? SYS_FS_RES_SUCCESS : SYS_FS_RES_FAILURE;
}

typedef struct {
    sd_card_manager_mode_t mode;
    bool enable;
    sd_card_manager_reply_target_t replyTarget;
    uint32_t replyGeneration;
    bool opGetTagValid;
} settings_t;
static settings_t gSettings;
static settings_t *gpSDCardSettings = &gSettings;

static struct {
    bool lastOperationSuccess;
    uint8_t driveSelectFailures;
    int currentProcessState;
} gSDCardData;

%(eof)s

static char gLog[512];
static void note(const char *s) { strncat(gLog, s, sizeof(gLog) - strlen(gLog) - 1); }
static void sd_card_manager_LatchAsyncError(int32_t code,
        sd_card_manager_reply_target_t t, uint32_t g) {
    char b[64]; snprintf(b, sizeof b, "L%%ld/%%d/%%lu;", (long)code, (int)t,
                         (unsigned long)g); note(b);
}
static void sd_get_end_before_data(sd_get_end_t why) {
    char b[32]; snprintf(b, sizeof b, "E%%d;", (int)why); note(b);
}
static size_t sd_card_manager_DataReadyCB(sd_card_manager_mode_t m,
        uint8_t *buf, size_t len) {
    char b[32]; snprintf(b, sizeof b, "D%%d;", (int)m); note(b);
    (void)buf; return len;
}
static void Streaming_SdInterfaceReleased(void) { note("R;"); }

%(step)s

%(select)s

%(helper)s

static void fail_arm(void) %(arm)s

/* One pass through CURRENT_DRIVE's failure test, as the state machine runs it:
 * `if (!sd_SelectDrive()) { <the arm> }` (pinned by source check P). */
static bool current_drive(void) {
    if (!sd_SelectDrive()) { fail_arm(); return false; }
    return true;
}

static int fails;
static void expect(const char *label, bool ok, const char *detail) {
    printf("%%s %%s%%s%%s\n", ok ? "ok  " : "FAIL", label, ok ? "" : ": ",
           ok ? "" : detail);
    if (!ok) fails++;
}

static void arm_with(sd_card_manager_mode_t mode) {
    gSettings.mode = mode;
    gSettings.enable = true;
    gSettings.replyTarget = SD_CARD_REPLY_WIFI_TCP;
    gSettings.replyGeneration = 42u;
    gSettings.opGetTagValid = false;
    gSDCardData.lastOperationSuccess = true;
    gSDCardData.currentProcessState = -1;
    gLog[0] = '\0';
}

int main(void) {
    char name[128], det[160];
    const int LIMIT = SD_DRIVE_SELECT_MAX_FAILURES;

    /* S: the step table. */
    expect("S the limit is SD_MOUNT_MAX_RETRIES",
           SD_DRIVE_SELECT_MAX_FAILURES == SD_MOUNT_MAX_RETRIES && LIMIT > 1,
           "limit differs");
    for (int f = 0; f <= 255; f++) {
        sd_drive_select_step_t want = (f >= LIMIT) ? SD_DRIVE_SELECT_GIVE_UP
                                                   : SD_DRIVE_SELECT_RETRY;
        if (sd_DriveSelectStep((uint8_t)f) != want) {
            snprintf(det, sizeof det, "failures=%%d", f);
            expect("S step table", false, det);
            break;
        }
        if (f == 255) expect("S step table", true, "");
    }

    /* C: the counter. */
    memset(&gSDCardData, 0, sizeof gSDCardData);
    gDriveOk = false;
    for (int i = 0; i < 300; i++) sd_SelectDrive();
    expect("C a failure adds one and saturates",
           gSDCardData.driveSelectFailures == UINT8_MAX, "not saturated");
    gDriveOk = true;
    expect("C a success returns true", sd_SelectDrive(), "returned false");
    expect("C a success zeroes the count", gSDCardData.driveSelectFailures == 0,
           "count kept");
    gDriveOk = false;
    expect("C a failure returns false", !sd_SelectDrive(), "returned true");
    expect("C one failure counts one", gSDCardData.driveSelectFailures == 1,
           "count wrong");

    /* B: every mode but NONE and READ. */
    for (int m = 0; m <= (int)SD_CARD_MANAGER_MODE_COMPUTE_CRC; m++) {
        if (m == (int)SD_CARD_MANAGER_MODE_NONE ||
            m == (int)SD_CARD_MANAGER_MODE_READ) continue;
        const bool write = (m == (int)SD_CARD_MANAGER_MODE_WRITE);
        memset(&gSDCardData, 0, sizeof gSDCardData);
        arm_with((sd_card_manager_mode_t)m);
        gDriveOk = false;
        int gaveUpAt = 0;
        for (int k = 1; k <= LIMIT + 2 && !gaveUpAt; k++) {
            gSettings.mode = (sd_card_manager_mode_t)m;   /* INIT re-arms nothing; the mode is what was left */
            current_drive();
            if (gSettings.mode == SD_CARD_MANAGER_MODE_NONE) gaveUpAt = k;
            else if (k < LIMIT) {
                if (!gSettings.enable || strchr(gLog, 'R')) {
                    snprintf(name, sizeof name, "B mode %%d: SD left alone below the limit", m);
                    expect(name, false, gLog);
                }
            }
        }
        snprintf(name, sizeof name, "B mode %%d: gives up at failure %%d, not before", m, LIMIT);
        snprintf(det, sizeof det, "gave up at %%d", gaveUpAt);
        expect(name, gaveUpAt == LIMIT, det);
        snprintf(name, sizeof name, "B mode %%d: count restarts at the give-up", m);
        expect(name, gSDCardData.driveSelectFailures == 0, "count kept");
        snprintf(name, sizeof name, "B mode %%d: result failed, state ERROR", m);
        expect(name, !gSDCardData.lastOperationSuccess &&
               gSDCardData.currentProcessState == SD_CARD_MANAGER_PROCESS_STATE_ERROR,
               "result/state wrong");
        snprintf(name, sizeof name, "B mode %%d: %%s", m,
                 write ? "WRITE disables SD and releases streaming once"
                       : "a non-WRITE mode leaves SD enabled, streaming alone");
        if (write)
            expect(name, !gSettings.enable && strcmp(gLog, "R;") == 0, gLog);
        else
            expect(name, gSettings.enable && gLog[0] == '\0', gLog);
    }

    /* R: recovery after a give-up. */
    memset(&gSDCardData, 0, sizeof gSDCardData);
    arm_with(SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    gDriveOk = false;
    for (int k = 0; k < LIMIT; k++) {
        gSettings.mode = SD_CARD_MANAGER_MODE_LIST_DIRECTORY; current_drive();
    }
    expect("R precondition: the first command gave up",
           gSettings.mode == SD_CARD_MANAGER_MODE_NONE, "did not give up");
    arm_with(SD_CARD_MANAGER_MODE_GET_SPACE);
    current_drive();
    expect("R the next command keeps its mode on its first failure",
           gSettings.mode == SD_CARD_MANAGER_MODE_GET_SPACE &&
           gSDCardData.driveSelectFailures == 1, "gave up at once");
    gDriveOk = true;
    expect("R a later select succeeds", current_drive(), "failed");
    expect("R the success zeroes the count", gSDCardData.driveSelectFailures == 0,
           "count kept");

    /* T: a success between failures restarts the count. */
    memset(&gSDCardData, 0, sizeof gSDCardData);
    arm_with(SD_CARD_MANAGER_MODE_WRITE);
    gDriveOk = false;
    for (int k = 0; k < LIMIT - 1; k++) current_drive();
    gDriveOk = true; current_drive();
    gDriveOk = false;
    for (int k = 0; k < LIMIT - 1; k++) current_drive();
    expect("T failures split by a success never give up",
           gSettings.mode == SD_CARD_MANAGER_MODE_WRITE && gSettings.enable,
           "gave up");

    /* G: a GET at its first failure, and at the limit. */
    memset(&gSDCardData, 0, sizeof gSDCardData);
    arm_with(SD_CARD_MANAGER_MODE_READ);
    gDriveOk = false;
    current_drive();
    snprintf(det, sizeof det, "L%%d/%%d/42;D%%d;", (int)SD_ASYNC_ERR_MASS_STORAGE,
             (int)SD_CARD_REPLY_WIFI_TCP, (int)SD_CARD_MANAGER_MODE_READ);
    expect("G a GET is terminated at its first failed select",
           strcmp(gLog, det) == 0 && gSettings.mode == SD_CARD_MANAGER_MODE_NONE,
           gLog);
    gSDCardData.driveSelectFailures = (uint8_t)(LIMIT - 1);
    arm_with(SD_CARD_MANAGER_MODE_READ);
    current_drive();
    expect("G a GET reaching the limit is terminated exactly once",
           strcmp(gLog, det) == 0 && gSettings.mode == SD_CARD_MANAGER_MODE_NONE
           && gSDCardData.driveSelectFailures == 0, gLog);

    printf("%%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""


def pins(mgr):
    """P: source pins on the comment-stripped manager. -> list of problems."""
    probs = []
    span = function_span(mgr, "sd_SelectDrive")
    if span is None:
        return ["no definition of sd_SelectDrive"]
    sel_lo, sel_hi = span
    calls = [m.start() for m in re.finditer(r"\bSYS_FS_CurrentDriveSet\s*\(", mgr)]
    if len(calls) != 1 or not sel_lo <= calls[0] <= sel_hi:
        probs.append("SYS_FS_CurrentDriveSet must be called only inside "
                     "sd_SelectDrive (found %d call(s))" % len(calls))
    m = re.search(r"case\s+SD_CARD_MANAGER_PROCESS_STATE_CURRENT_DRIVE\s*:\s*"
                  r"if\s*\(\s*!\s*sd_SelectDrive\s*\(\s*\)\s*\)\s*\{", mgr)
    if not m:
        probs.append("CURRENT_DRIVE must begin `if (!sd_SelectDrive()) {`")
    arm = enclosing_block(mgr, ANCHOR, "arm")
    arm_lo = mgr.index(arm)
    arm_hi = arm_lo + len(arm)
    for w in re.finditer(r"\b%s\s*(=(?!=)|\+\+|--|\+=|-=)|(\+\+|--)\s*"
                         r"gSDCardData\s*\.\s*%s\b" % (COUNTER, COUNTER), mgr):
        if not (sel_lo <= w.start() <= sel_hi or arm_lo <= w.start() <= arm_hi):
            line = mgr.count("\n", 0, w.start()) + 1
            probs.append("%s is written outside sd_SelectDrive and the "
                         "give-up (comment-stripped line %d)" % (COUNTER, line))
    return probs


def build(mgr_text, hdr_text, frame_text):
    mgr = strip_comments(mgr_text)
    hdr = strip_comments(hdr_text)
    frame = strip_comments(frame_text)
    eof = re.search(r'static\s+const\s+char\s+eofMarker\s*\[\s*\]\s*=\s*"[^"]*"\s*;',
                    mgr)
    if not eof:
        raise Refused("no `static const char eofMarker[] = \"...\";`")
    probs = pins(mgr)
    c = SCAFFOLD % dict(
        mode_enum=enum_block(hdr, "sd_card_manager_mode_t", SDMGR_H),
        target_enum=enum_block(hdr, "sd_card_manager_reply_target_t", SDMGR_H),
        end_enum=enum_block(frame, "sd_get_end_t", FRAME_H),
        state_enum=enum_block(mgr, "sd_card_manager_processState_t", SDMGR),
        mass=define(hdr, "SD_ASYNC_ERR_MASS_STORAGE", SDMGR_H),
        maxr=define(mgr, "SD_MOUNT_MAX_RETRIES", SDMGR),
        maxd=define(mgr, "SD_DRIVE_SELECT_MAX_FAILURES", SDMGR),
        step_enum=enum_block(mgr, "sd_drive_select_step_t", SDMGR),
        eof=eof.group(0),
        step=helper_def(mgr, "sd_DriveSelectStep", "sd_drive_select_step_t"),
        select=helper_def(mgr, "sd_SelectDrive", "bool"),
        helper=helper_def(mgr),
        arm=enclosing_block(mgr, ANCHOR, "arm"))
    return c, probs


def check(texts, workdir):
    """-> (ok, output). Refused propagates."""
    c, probs = build(*texts)
    rc, out = compile_run(c, workdir, "check1478")
    for p in probs:
        out += "FAIL P %s\n" % p
    if not probs:
        out += "ok   P source pins\n"
    return rc == 0 and not probs, out


def sources():
    return [read(p) for p in (SDMGR, SDMGR_H, FRAME_H)]


GIVE_UP_IF = ("                if (sd_DriveSelectStep(gSDCardData.driveSelectFailures)\n"
              "                        == SD_DRIVE_SELECT_GIVE_UP) {\n")

# (label, source index, old, new): each breaks ONE guarded property.
MUTANTS = (
    ("no give-up at all (main's behaviour)", 0, GIVE_UP_IF, "                if (0) {\n"),
    ("the bound is off by one (>)", 0,
     "    return (failures >= SD_DRIVE_SELECT_MAX_FAILURES) ? SD_DRIVE_SELECT_GIVE_UP",
     "    return (failures > SD_DRIVE_SELECT_MAX_FAILURES) ? SD_DRIVE_SELECT_GIVE_UP"),
    ("a success does not zero the count", 0,
     "        return false;\n    }\n    gSDCardData.driveSelectFailures = 0U;\n    return true;",
     "        return false;\n    }\n    return true;"),
    ("the count does not saturate", 0,
     "        if (gSDCardData.driveSelectFailures < UINT8_MAX) {\n"
     "            gSDCardData.driveSelectFailures++;\n        }",
     "        gSDCardData.driveSelectFailures++;"),
    ("the give-up keeps the count (no recovery budget)", 0,
     "                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "                    gSDCardData.driveSelectFailures = 0U;\n",
     "                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"),
    ("the give-up leaves the mode armed", 0,
     "                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "                    gSDCardData.driveSelectFailures = 0U;\n",
     "                    gSDCardData.driveSelectFailures = 0U;\n"),
    ("WRITE does not disable SD", 0,
     "                        gpSDCardSettings->enable = false;\n"
     "                        Streaming_SdInterfaceReleased();   /* #759 */\n",
     "                        Streaming_SdInterfaceReleased();   /* #759 */\n"),
    ("WRITE does not release streaming", 0,
     "                        Streaming_SdInterfaceReleased();   /* #759 */\n", ""),
    ("every mode disables SD (#616 broken)", 0,
     "                    if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {\n"
     "                        gpSDCardSettings->enable = false;",
     "                    if (1) {\n"
     "                        gpSDCardSettings->enable = false;"),
    ("INIT zeroes the count too", 0,
     "                    gSDCardData.mountRetryCount = 0;\n"
     "                    gSDCardData.remountWaiting = false;   /* #1422 */\n",
     "                    gSDCardData.mountRetryCount = 0;\n"
     "                    gSDCardData.driveSelectFailures = 0;\n"
     "                    gSDCardData.remountWaiting = false;   /* #1422 */\n"),
    ("CURRENT_DRIVE bypasses the counter", 0,
     "            if (!sd_SelectDrive()) {\n",
     "            if (SYS_FS_CurrentDriveSet(SD_CARD_MANAGER_DISK_MOUNT_NAME) == SYS_FS_RES_FAILURE) {\n"),
    ("a GET at the limit is not terminated", 0,
     "                    gSDCardData.lastOperationSuccess = false;\n"
     "                    sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);   /* #1474 */\n",
     "                    gSDCardData.lastOperationSuccess = false;\n"),
)


def self_test():
    base = [t.replace("\r\n", "\n") for t in sources()]
    work = tempfile.mkdtemp(prefix="check1478_")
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
    work = tempfile.mkdtemp(prefix="check1478_")
    try:
        ok, out = check(sources(), work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    sys.stdout.write(out)
    print("check_1478: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
