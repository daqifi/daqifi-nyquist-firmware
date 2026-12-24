#!/usr/bin/env python3
"""SD:FORmat formats a card without a FAT volume, and FORmat? always ends.

SD:FORmat publishes status 1 ("in progress") and answers OK; the SD task then
mounts the card on its way to the FORMAT state. Before the fix the mount gate
accepted only FAT16/FAT32 for EVERY mode, so an exFAT or a blank card was
refused with the log line "Unsupported filesystem - reformat as FAT32" -- by
the command that does exactly that. And since only the FORMAT state wrote an
end status, FORmat? answered 1 until a reboot, there and after every other way
a format can end before it starts.

This check compiles the REAL pieces out of sd_card_manager.c -- the mount
success arm, the mount give-up arm, the drive-select failure arm, the ERROR
state, the end of UNMOUNT_DISK and the static helpers those call, and the
format status functions -- and runs them:

  M  a mounted card with no FAT volume, or FAT12: FORMAT goes on to
     CURRENT_DRIVE still armed; every other mode ends in ERROR, disarmed, as
     before. A FAT32 card goes on for every mode.
  E  a format that ends before it starts reports -1: the mount gave up, the
     drive select gave up, the mode was cleared by a teardown (standby,
     SD:ENAble 1). A drive select that will be retried is still "in progress".
  K  the end of another operation leaves a finished format's status (2 or -1)
     and an idle status alone.
  P  source pin: the handler publishes the pending status and the mode in ONE
     critical section. E reads "pending, but the mode is not FORMAT" as an
     ended format, so the SD task must never see the handler half way.

What this does NOT prove: that f_mkfs succeeds on such a card. That needs a
board and an exFAT card.

Usage: check_sd_format_ends.py [--self-test]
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
    Refused, read, enum_block, define, enclosing_block, compile_run,
    drive_select_defs, SDMGR, SDMGR_H)
from check_1479_op_completion_bound import (   # noqa: E402
    SCPI_SD, STATICS, case_body, fn_def, static_decl, typedef_struct)

SCAFFOLD = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void *SemaphoreHandle_t;
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#define xSemaphoreGive(s) ((void)(s))
#define LOG_E(...) ((void)0)
#define LOG_D(...) ((void)0)
#define SD_CARD_MANAGER_DISK_MOUNT_NAME "/mnt/Daqifi"

%(mode_enum)s
%(target_enum)s
%(ticket_t)s
%(state_enum)s
%(mass)s
%(dsel)s

typedef struct { sd_card_manager_mode_t mode; bool enable; } settings_t;
static settings_t gSettings;
static settings_t *gpSDCardSettings = &gSettings;
static struct {
    bool lastOperationSuccess;
    bool discMounted;
    bool remountWaiting;
    bool errorRemountPending;
    bool fileSplittingEnabled;
    uint8_t driveSelectFailures;
    int currentProcessState;
    SemaphoreHandle_t opCompleteSemaphore;
    bool spaceResultValid;
    uint64_t spaceResultFreeBytes;
    uint64_t spaceResultTotalBytes;
} gSDCardData;

/* The card: what FATFS_getfree finds on it. FS_NONE is f_getfree's
 * FR_NO_FILESYSTEM (13), which leaves the caller's FATFS pointer alone. */
#define FS_NONE 0
#define FS_FAT12 1
#define FS_FAT16 2
#define FS_FAT32 3
typedef struct { uint8_t fs_type; } FATFS;
static FATFS gVolume;
static int FATFS_getfree(const char *path, uint32_t *nclst, FATFS **fs) {
    (void)path;
    if (gVolume.fs_type == FS_NONE) return 13;
    *nclst = 1000u;
    *fs = &gVolume;
    return 0;
}
static void Streaming_SdInterfaceReleased(void) {}
static void sd_get_fail_before_open(int32_t code) { (void)code; }
static uint32_t gDiskFormatSectorsWritten;

%(result_t)s
%(statics)s
%(funcs)s

static void mounted(void) %(mounted)s
static void mount_give_up(void) %(giveup)s
static void select_failed(void) %(select)s
static void state_error(void) { do { %(error)s } while (0); }
static void unmount_end(void) { %(unmount)s }

static int fails;
static void expect(const char *label, bool ok) {
    printf("%%s %%s\n", ok ? "ok  " : "FAIL", label);
    if (!ok) fails++;
}

/* What the handler leaves: enabled, armed, status "in progress" for FORMAT. */
static void arm(sd_card_manager_mode_t m) {
    memset(&gSDCardData, 0, sizeof gSDCardData);
    gSDCardData.currentProcessState = -1;
    gSettings.mode = m;
    gSettings.enable = true;
    sd_card_manager_ClearFormatStatus();
    if (m == SD_CARD_MANAGER_MODE_FORMAT) sd_card_manager_SetFormatPending();
}
static bool to_error(void) {
    return gSDCardData.currentProcessState == SD_CARD_MANAGER_PROCESS_STATE_ERROR;
}
/* ERROR -> UNMOUNT_DISK -> INIT. */
static void error_to_init(void) {
    state_error();
    if (gSDCardData.currentProcessState == SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK)
        unmount_end();
}

int main(void) {
    char name[128];
    const int none = FS_NONE, fat12 = FS_FAT12;
    const int cards[] = {none, fat12, FS_FAT32};
    const char *cardNames[] = {"no FAT volume", "FAT12", "FAT32"};

    for (int c = 0; c < 3; c++) {
        for (int m = SD_CARD_MANAGER_MODE_NONE + 1;
             m <= (int)SD_CARD_MANAGER_MODE_COMPUTE_CRC; m++) {
            arm((sd_card_manager_mode_t)m);
            gVolume.fs_type = (uint8_t)cards[c];
            mounted();
            if (m == SD_CARD_MANAGER_MODE_FORMAT || cards[c] == FS_FAT32) {
                snprintf(name, sizeof name, "M %%s, mode %%d%%s: goes on, still armed",
                         cardNames[c], m,
                         m == SD_CARD_MANAGER_MODE_FORMAT ? " (FORMAT)" : "");
                expect(name, gSDCardData.currentProcessState ==
                             SD_CARD_MANAGER_PROCESS_STATE_CURRENT_DRIVE
                       && (int)gSettings.mode == m && gSDCardData.discMounted);
            } else {
                snprintf(name, sizeof name, "M %%s, mode %%d: refused, disarmed",
                         cardNames[c], m);
                expect(name, to_error() && gSettings.mode == SD_CARD_MANAGER_MODE_NONE);
            }
        }
    }

    arm(SD_CARD_MANAGER_MODE_FORMAT);
    mount_give_up();
    expect("E the mount gave up: ERROR", to_error());
    error_to_init();
    expect("E the mount gave up: FORmat? reads -1", sd_card_manager_GetFormatStatus() == -1);

    arm(SD_CARD_MANAGER_MODE_FORMAT);
    for (int k = 1; k <= SD_DRIVE_SELECT_MAX_FAILURES; k++) {
        gSDCardData.driveSelectFailures++;
        select_failed();
        error_to_init();
        if (k < SD_DRIVE_SELECT_MAX_FAILURES) {
            snprintf(name, sizeof name, "E failed select %%d, a retry is coming: "
                     "still in progress", k);
            expect(name, sd_card_manager_GetFormatStatus() == 1
                   && gSettings.mode == SD_CARD_MANAGER_MODE_FORMAT);
        }
    }
    expect("E the drive select gave up: FORmat? reads -1",
           sd_card_manager_GetFormatStatus() == -1);

    arm(SD_CARD_MANAGER_MODE_FORMAT);
    gSettings.mode = SD_CARD_MANAGER_MODE_NONE;   /* standby, SD:ENAble 1 */
    unmount_end();
    expect("E torn down before it started: FORmat? reads -1",
           sd_card_manager_GetFormatStatus() == -1);

    const int kept[] = {0, 2, -1};
    for (int i = 0; i < 3; i++) {
        arm(SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
        gFormatStatus = kept[i];
        mount_give_up();
        error_to_init();
        snprintf(name, sizeof name, "K another operation ends: status %%d is kept", kept[i]);
        expect(name, sd_card_manager_GetFormatStatus() == kept[i]);
    }

    printf("%%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""


def static_void_helpers(mgr, text, have):
    """Names of the file's own `static void f(void)` functions `text` calls."""
    out = []
    for name in re.findall(r"\b(sd_\w+)\s*\(\s*\)\s*;", text):
        if name not in have and name not in out and function_span(mgr, name):
            out.append(name)
    return out


def unmount_tail(mgr):
    """The straight-line end of UNMOUNT_DISK, up to its return to INIT."""
    body = case_body(mgr, "UNMOUNT_DISK")
    m = re.search(r"gSDCardData\.fileSplittingEnabled\s*=\s*false\s*;[^{}]*"
                  r"currentProcessState\s*=\s*SD_CARD_MANAGER_PROCESS_STATE_INIT\s*;",
                  body)
    if not m:
        raise Refused("no end of UNMOUNT_DISK that returns to INIT")
    return m.group(0)


def pins(scpi):
    span = function_span(scpi, "SCPI_StorageSDFormat")
    if span is None:
        return ["no definition of SCPI_StorageSDFormat"]
    if not re.search(r"taskENTER_CRITICAL\s*\(\s*\)\s*;\s*"
                     r"sd_card_manager_SetFormatPending\s*\(\s*\)\s*;\s*"
                     r"pSDCardRuntimeConfig->mode\s*=\s*SD_CARD_MANAGER_MODE_FORMAT\s*;\s*"
                     r"taskEXIT_CRITICAL\s*\(\s*\)\s*;", scpi[span[0]:span[1]]):
        return ["SCPI_StorageSDFormat must publish the pending status and the "
                "mode in one critical section"]
    return []


def build(mgr_text, hdr_text, scpi_text):
    mgr = strip_comments(mgr_text)
    hdr = strip_comments(hdr_text)
    error = case_body(mgr, "ERROR")
    if not error:
        raise Refused("no ERROR state")
    tail = unmount_tail(mgr)
    funcs = ["sd_card_manager_GetFormatStatus", "sd_card_manager_SetFormatPending",
             "sd_card_manager_ClearFormatStatus", "sd_OpSlot", "sd_OpPublishLocked"]
    funcs += static_void_helpers(mgr, error + tail, funcs)
    c = SCAFFOLD % dict(
        mode_enum=enum_block(hdr, "sd_card_manager_mode_t", SDMGR_H),
        target_enum=enum_block(hdr, "sd_card_manager_reply_target_t", SDMGR_H),
        ticket_t=typedef_struct(hdr, "sd_card_manager_op_ticket_t", SDMGR_H),
        state_enum=enum_block(mgr, "sd_card_manager_processState_t", SDMGR),
        mass=define(hdr, "SD_ASYNC_ERR_MASS_STORAGE", SDMGR_H),
        dsel=drive_select_defs(mgr),
        result_t=typedef_struct(mgr, "sd_op_result_t", SDMGR),
        statics="\n".join(static_decl(mgr, n) for n in
                          STATICS + ("gFormatStatus", "gFormatSectorsEstimate")),
        funcs="\n\n".join(fn_def(mgr, n) for n in funcs),
        mounted=enclosing_block(mgr, "FATFS *fs = NULL;", "mounted"),
        giveup=enclosing_block(mgr, '"[SD] Mount failed after %d attempts', "give-up"),
        select=enclosing_block(mgr, '"[%s:%d]Error Setting SD Card drive"', "select"),
        error=error,
        unmount=tail)
    return c, pins(strip_comments(scpi_text))


def check(texts, workdir):
    """-> (ok, output). Refused propagates."""
    c, probs = build(*texts)
    rc, out = compile_run(c, workdir, "check_sd_format_ends")
    for p in probs:
        out += "FAIL P %s\n" % p
    if not probs:
        out += "ok   P source pin\n"
    return rc == 0 and not probs, out


def sources():
    return [read(p) for p in (SDMGR, SDMGR_H, SCPI_SD)]


# (label, source index, old, new): each breaks ONE guarded property.
MUTANTS = (
    ("the mount gate also applies to FORMAT", 0,
     "                    if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_FORMAT\n"
     "                        || (FATFS_getfree",
     "                    if (0\n                        || (FATFS_getfree"),
    ("the mount gate is gone for every mode", 0,
     "                    if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_FORMAT\n"
     "                        || (FATFS_getfree",
     "                    if (1\n                        || (FATFS_getfree"),
    ("an early end does not write the status", 0,
     "                sd_FormatSignalTornDown();\n", ""),
    ("a retry on its way reads as failed", 0,
     "    if (gFormatStatus == 1 && gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_FORMAT) {",
     "    if (gFormatStatus == 1) {"),
    ("another operation's end overwrites a finished format", 0,
     "    if (gFormatStatus == 1 && gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_FORMAT) {",
     "    if (gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_FORMAT) {"),
    ("the handler publishes in two steps", 2,
     "    taskENTER_CRITICAL();\n"
     "    sd_card_manager_SetFormatPending();  // Immediately visible to FORmat? queries\n",
     "    sd_card_manager_SetFormatPending();  // Immediately visible to FORmat? queries\n"
     "    taskENTER_CRITICAL();\n"),
)


def self_test():
    base = sources()
    work = tempfile.mkdtemp(prefix="check_sd_format_")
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
            mok, mout = check(texts, work)
            why = next((ln for ln in mout.splitlines()
                        if ln.startswith("FAIL")), "")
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
    work = tempfile.mkdtemp(prefix="check_sd_format_")
    try:
        ok, out = check(sources(), work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    sys.stdout.write(out)
    print("check_sd_format_ends: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
