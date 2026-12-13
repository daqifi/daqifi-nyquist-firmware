#!/usr/bin/env python3
"""#1422: after a card drop, the session manifest is resumed and the records
the drop lost are written again, so the index stays complete.

Operator ruling 2026-12-11: after a card drop a short manifest is not refused;
recording resumes and the lost entries are rewritten from a clean record
boundary; integrity rules that are not about swapped cards stay (#1124 r11:
never append onto an unterminated fragment).

The manifest used to reach the card only when it was closed, so a drop lost
every record of the session (FatFs keeps written bytes in its per-file sector
cache until a sync). Now the manifest is synced at the periodic flush (outside
the rotation window, which #924 kept free of metadata writes) or at once when
the held-record queue is full; the records written since the last good sync
are held as text; and the resume trims the file back to the last durable line
end and writes the held records again.

BEHAVIOUR. sd_card_manager.c is not host-compilable, so this check extracts the
REAL manifest functions (append, write, hold, sync, close, resume) and compiles
them against a fake file layer that models the one property that matters: a
written byte reaches the card only on a successful sync. Scenarios drive drops,
syncs that land but report failure, a fragment a successful close persisted,
a manifest that vanished, and queue overflow, and assert the exact bytes left
on the card. Each behaviour mutant must make a named scenario fail.

WIRING (W1-W3). What the scenarios cannot reach is pinned in comment-stripped
source:
  W1  the ownership gate claims our closed manifest when it is no LONGER than
      we wrote (mst.fsize <= manifestBytes), not only when it is exactly that;
  W2  creating the manifest resets the durable boundary and the held records;
  W3  the session-end reset does too, so a session never inherits them;
  W4  the periodic flush syncs the manifest after the data file's own sync
      succeeded (the scenarios call that step directly).

WHAT A CORRECT CHANGE WILL BREAK: renaming these functions or fields fails the
extraction with the behaviour intact. Update the pin in the same PR; do not
delete it.

usage: check_1422_manifest_rewrite.py [--out BIN]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                          function_span)
from check_1422_remount_step import (read, define_int,       # noqa: E402
                                     Refused)

SRC = os.path.join(HERE, os.pardir, os.pardir, "firmware", "src")
SDMGR = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.c")

FUNCS = ["sd_HoldManifestRecord", "sd_ManifestDurableAt", "sd_ManifestLanded",
         "sd_SyncManifest",
         "sd_WriteManifestRecord", "sd_AppendManifestLine",
         "sd_CloseSessionManifest", "sd_ResumeSessionManifest"]


def extract_fn(code, name):
    """The ONE definition of `name` (an `__attribute__((...))` allowed in the
    signature), by balanced braces over comment-stripped text."""
    defs = list(re.finditer(
        r"^static[\w \t\*]*(?:__attribute__\(\(\w+\)\)[ \t]*)?\b%s\s*\([^;{]*\)\s*\{"
        % re.escape(name), code, re.M))
    if len(defs) != 1:
        raise Refused("%d definitions of %s, need 1" % (len(defs), name))
    span = function_span(code[defs[0].start():], name)
    return code[defs[0].start():defs[0].start() + span[1] + 1]


SCAFFOLD = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef intptr_t SYS_FS_HANDLE;
#define SYS_FS_HANDLE_INVALID ((SYS_FS_HANDLE)-1)
typedef enum { SYS_FS_RES_SUCCESS = 0, SYS_FS_RES_FAILURE = -1 } SYS_FS_RESULT;
enum { SYS_FS_FILE_OPEN_READ, SYS_FS_FILE_OPEN_WRITE, SYS_FS_FILE_OPEN_READ_PLUS };
enum { SYS_FS_SEEK_SET, SYS_FS_SEEK_CUR, SYS_FS_SEEK_END };
#define SD_TASK_SCRATCH static
#define SD_MANIFEST_LINE_MAX 136u
#define SD_SESSION_MANIFEST_PATH_MAX 96u
#define SD_MANIFEST_WRITE_TRIES /*@@TRIES@@*/u
#define SD_MANIFEST_PENDING_MAX /*@@PMAX@@*/u

static char logbuf[8192];
#define LOGX(...) do { size_t n_ = strlen(logbuf); \
    snprintf(logbuf + n_, sizeof(logbuf) - n_, __VA_ARGS__); \
    n_ = strlen(logbuf); snprintf(logbuf + n_, sizeof(logbuf) - n_, "\n"); } while (0)
#define LOG_E(...) LOGX(__VA_ARGS__)
#define LOG_I(...) LOGX(__VA_ARGS__)
#define LOG_D(...) do { } while (0)

static struct {
    SYS_FS_HANDLE manifestHandle;
    uint32_t manifestBytes;
    uint32_t manifestLines;
    bool manifestFragmentPending;
    uint32_t manifestBytesSynced;
    uint32_t manifestBytesClaim;
    bool manifestSyncUnconfirmed;
    uint8_t manifestPendingCount;
    uint8_t manifestUnheld;
    uint8_t manifestPendingLen[SD_MANIFEST_PENDING_MAX];
    char manifestPending[SD_MANIFEST_PENDING_MAX][SD_MANIFEST_LINE_MAX];
    char filePath[96];
    uint64_t currentFileBytes;
    uint32_t fileCrcRunning;
    bool fileRecordIsPrefix;
} gSDCardData;

/* ---- fake card: a write reaches the card only on a successful sync ----
 * Modelled on FatFs (ff.c): a write, a truncate and a create mark the file
 * modified; a sync with nothing modified is a no-op that reports success --
 * even with the card gone, since disk_status always returns 0 (diskio.c); a
 * FAILED sync clears the flag anyway (f_sync clears FA_MODIFIED after sync_fs
 * whatever it returned); and a create is not on the card until a sync. */
#define CAP 4096
static char card[CAP]; static int cardLen; static bool cardExists;
static char work[CAP]; static int workLen; static int pos;
static bool dropped;      /* card gone: syncs fail, opens fail */
static bool syncLands;    /* a failing sync that reaches the card anyway */
static bool syncFailOnce; /* the next sync fails, card attached, nothing lands */
static bool dropAfterOpen;/* the next open succeeds, then the card goes */
static bool modified;     /* FatFs FA_MODIFIED */
static int shortPlan;     /* 1: next write 3 B, then one write of 0 B
                             2: next write 5 B, then every write 0 B
                             3: every write 0 B (nothing lands)
                             4: next write copies 7 B and reports -1, as
                                Harmony does for a part-way failure; then
                                every write -1 (FatFs latches fp->err) */
static int shortStage;

static SYS_FS_HANDLE SYS_FS_FileOpen(const char* p, int mode) {
    (void)p;
    if (dropped) { return SYS_FS_HANDLE_INVALID; }
    if (mode == SYS_FS_FILE_OPEN_READ_PLUS) {
        if (!cardExists) { return SYS_FS_HANDLE_INVALID; }
        memcpy(work, card, (size_t)cardLen); workLen = cardLen; pos = 0;
        modified = false;
    } else {
        workLen = 0; pos = 0; modified = true;   /* on the card at a sync */
    }
    if (dropAfterOpen) { dropAfterOpen = false; dropped = true; }
    return (SYS_FS_HANDLE)1;
}
static size_t SYS_FS_FileWrite(SYS_FS_HANDLE h, const void* b, size_t n) {
    (void)h;
    if (shortPlan == 1) {
        if (shortStage == 0) { n = n < 3 ? n : 3; shortStage = 1; }
        else { shortPlan = 0; shortStage = 0; return 0; }
    } else if (shortPlan == 2) {
        if (shortStage == 0) { n = n < 5 ? n : 5; shortStage = 1; }
        else { return 0; }
    } else if (shortPlan == 3) {
        return 0;
    } else if (shortPlan == 4) {
        if (shortStage == 0) {
            n = n < 7 ? n : 7; shortStage = 1;
            memcpy(work + pos, b, n); pos += (int)n;
            if (pos > workLen) { workLen = pos; }
        }
        return (size_t)-1;   /* modified is NOT set: f_write sets it at its end */
    }
    memcpy(work + pos, b, n); pos += (int)n;
    if (pos > workLen) { workLen = pos; }
    if (n > 0u) { modified = true; }
    return n;
}
static void commit(void) {
    memcpy(card, work, (size_t)workLen); cardLen = workLen; cardExists = true;
}
static SYS_FS_RESULT SYS_FS_FileSync(SYS_FS_HANDLE h) {
    (void)h;
    if (!modified) { return SYS_FS_RES_SUCCESS; }   /* no I/O, card or not */
    if (dropped || syncFailOnce) {
        if (modified && syncLands) { commit(); }
        syncFailOnce = false;
        modified = false;                      /* as f_sync does on failure */
        return SYS_FS_RES_FAILURE;
    }
    if (modified) { commit(); }
    modified = false;
    return SYS_FS_RES_SUCCESS;
}
static SYS_FS_RESULT SYS_FS_FileClose(SYS_FS_HANDLE h) { return SYS_FS_FileSync(h); }
static int32_t SYS_FS_FileSize(SYS_FS_HANDLE h) { (void)h; return workLen; }
static int32_t SYS_FS_FileSeek(SYS_FS_HANDLE h, int32_t off, int whence) {
    (void)h;
    pos = (whence == SYS_FS_SEEK_END) ? workLen : off;
    return pos;
}
static SYS_FS_RESULT SYS_FS_FileTruncate(SYS_FS_HANDLE h) {
    (void)h; workLen = pos; modified = true; return SYS_FS_RES_SUCCESS;
}
static int SYS_FS_Error(void) { return 0; }
static uint32_t CRC32_Finalize(uint32_t c) { return c; }
static int SdManifest_FormatLine(char* buf, size_t size, const char* path,
                                 uint64_t bytes, uint32_t crc, bool prefix) {
    return snprintf(buf, size, "%s,%llu,0x%08X%s\n", path,
                    (unsigned long long)bytes, (unsigned)crc, prefix ? ",P" : "");
}
static bool sd_SessionManifestPath(char* p, size_t n) {
    snprintf(p, n, "s.mfst"); return true;
}

static bool sd_WriteManifestRecord(const char* line, int lineLen, bool countLine);
static void sd_HoldManifestRecord(const char* line, int lineLen);
static void sd_ManifestDurableAt(uint32_t bytes);
static void sd_ManifestLanded(void);
static void sd_SyncManifest(void);

/*@@FUNCS@@*/

/* ---- harness ---- */
static int failures;
#define CHECK(name, cond) do { if (!(cond)) { \
    printf("[FAIL] %s: %s\n", name, #cond); failures++; return; } } while (0)

static void start(void) {
    memset(&gSDCardData, 0, sizeof(gSDCardData));
    memset(card, 0, sizeof(card)); memset(work, 0, sizeof(work));
    cardLen = workLen = pos = 0; cardExists = false;
    dropped = syncLands = syncFailOnce = dropAfterOpen = modified = false;
    shortPlan = shortStage = 0;
    logbuf[0] = '\0';
    gSDCardData.manifestHandle = SYS_FS_FileOpen("s.mfst", SYS_FS_FILE_OPEN_WRITE);
    sd_ManifestDurableAt(0u);       /* what sd_OpenSessionManifest does (W2) */
}
static void periodic(void) { sd_SyncManifest(); }   /* the flush's call (W4) */
static void append(const char* name) {
    snprintf(gSDCardData.filePath, sizeof(gSDCardData.filePath), "%s", name);
    gSDCardData.currentFileBytes = 100u;
    gSDCardData.fileCrcRunning = 0xABCDu;
    sd_AppendManifestLine();
}
/* the recovery: close the manifest, then the unmount invalidates the handle */
static void recover(void) {
    sd_CloseSessionManifest();
    gSDCardData.manifestHandle = SYS_FS_HANDLE_INVALID;
}
static bool card_is(const char* want) {
    return (cardLen == (int)strlen(want)) && (memcmp(card, want, (size_t)cardLen) == 0);
}
#define L(n) n ",100,0x0000ABCD\n"

static void s1_durable_at_the_periodic_flush_or_a_full_queue(void) {
    const char* T = "s1_durable_at_the_periodic_flush_or_a_full_queue";
    start(); append("a");
    CHECK(T, card_is(""));                     /* deferred: not in the window */
    periodic();
    CHECK(T, card_is(L("a")));
    append("b");
    CHECK(T, card_is(L("a")));
    append("c");                               /* queue full: synced at once */
    CHECK(T, card_is(L("a") L("b") L("c")));
    CHECK(T, gSDCardData.manifestPendingCount == 0u);
}
static void s2_drop_loses_a_record_and_the_resume_rewrites_it(void) {
    const char* T = "s2_drop_loses_a_record_and_the_resume_rewrites_it";
    start(); append("a"); append("b");
    dropped = true; append("c"); recover(); dropped = false;
    CHECK(T, card_is(L("a") L("b")));
    sd_ResumeSessionManifest();
    CHECK(T, gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID);
    CHECK(T, card_is(L("a") L("b") L("c")));
    CHECK(T, gSDCardData.manifestBytes == (uint32_t)cardLen);
    CHECK(T, strstr(logbuf, "1 record(s) rewritten") != NULL);
    append("d"); periodic();
    CHECK(T, card_is(L("a") L("b") L("c") L("d")));
}
static void s3_sync_that_landed_is_trimmed_not_duplicated(void) {
    const char* T = "s3_sync_that_landed_is_trimmed_not_duplicated";
    start(); append("a"); periodic();
    dropped = true; syncLands = true; append("b"); recover();
    dropped = false; syncLands = false;
    CHECK(T, card_is(L("a") L("b")));
    sd_ResumeSessionManifest();
    CHECK(T, card_is(L("a") L("b")));
}
static void s4_missing_with_nothing_durable_is_recreated(void) {
    const char* T = "s4_missing_with_nothing_durable_is_recreated";
    start(); dropped = true; append("a"); recover(); dropped = false;
    cardExists = false; cardLen = 0;
    sd_ResumeSessionManifest();
    CHECK(T, gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID);
    CHECK(T, card_is(L("a")));
}
static void s5_missing_after_records_were_durable_is_not_recreated(void) {
    const char* T = "s5_missing_after_records_were_durable_is_not_recreated";
    start(); append("a"); periodic();
    dropped = true; append("b"); recover(); dropped = false;
    cardExists = false; cardLen = 0;
    sd_ResumeSessionManifest();
    CHECK(T, gSDCardData.manifestHandle == SYS_FS_HANDLE_INVALID);
    CHECK(T, !cardExists);
    CHECK(T, strstr(logbuf, "not reopened") != NULL);
}
static void s6_longer_than_written_is_refused(void) {
    const char* T = "s6_longer_than_written_is_refused";
    start(); append("a"); recover();
    memcpy(card + cardLen, "zzzzzzzzzz\n", 11); cardLen += 11;
    sd_ResumeSessionManifest();
    CHECK(T, gSDCardData.manifestHandle == SYS_FS_HANDLE_INVALID);
    CHECK(T, card_is(L("a") "zzzzzzzzzz\n"));
    CHECK(T, strstr(logbuf, "changed during recovery") != NULL);
}
static void s7_shorter_than_durable_is_refused(void) {
    const char* T = "s7_shorter_than_durable_is_refused";
    start(); append("a"); append("b"); recover();
    cardLen = (int)strlen(L("a"));
    sd_ResumeSessionManifest();
    CHECK(T, gSDCardData.manifestHandle == SYS_FS_HANDLE_INVALID);
    CHECK(T, card_is(L("a")));
}
static void s8_fragment_a_close_persisted_is_trimmed_never_appended_onto(void) {
    const char* T = "s8_fragment_a_close_persisted_is_trimmed_never_appended_onto";
    start(); append("a"); periodic();
    shortPlan = 2; append("b");
    CHECK(T, gSDCardData.manifestFragmentPending);
    periodic();                        /* must not make the fragment durable */
    shortPlan = 0; shortStage = 0;
    recover();                         /* the close succeeds: fragment on card */
    CHECK(T, card_is(L("a") "b,100"));
    sd_ResumeSessionManifest();
    CHECK(T, card_is(L("a") L("b")));
    CHECK(T, !gSDCardData.manifestFragmentPending);
}
static void s9_overflow_is_reported_by_count(void) {
    const char* T = "s9_overflow_is_reported_by_count";
    start(); append("a"); periodic();
    dropped = true; append("b"); append("c"); append("d"); recover(); dropped = false;
    sd_ResumeSessionManifest();
    CHECK(T, card_is(L("a") L("b") L("c")));
    CHECK(T, strstr(logbuf, "lacks 1 record(s)") != NULL);
}
static void s10_a_terminated_short_rewrite_does_not_stop_the_rest(void) {
    const char* T = "s10_a_terminated_short_rewrite_does_not_stop_the_rest";
    start(); append("a"); periodic();
    dropped = true; append("b"); append("c"); recover(); dropped = false;
    shortPlan = 1;
    sd_ResumeSessionManifest();
    CHECK(T, card_is(L("a") "b,1\n" L("c")));
}

static void s11_records_after_a_fragment_are_held_for_the_resume(void) {
    const char* T = "s11_records_after_a_fragment_are_held_for_the_resume";
    start(); append("a"); periodic();
    shortPlan = 2; append("b");
    shortPlan = 0; shortStage = 0;
    append("c");                       /* not written (#1124 r11), but held */
    CHECK(T, card_is(L("a")));
    recover();
    sd_ResumeSessionManifest();
    CHECK(T, card_is(L("a") L("b") L("c")));
}

/* audit r1 F1: FatFs clears "modified" in a FAILED sync, so the next sync and
 * the close are no-ops that report success. Neither may release the records. */
static void s12_a_success_after_a_failed_sync_confirms_nothing(void) {
    const char* T = "s12_a_success_after_a_failed_sync_confirms_nothing";
    start(); append("a"); periodic();
    append("b"); syncFailOnce = true; append("c");   /* full: the sync fails */
    periodic();                                      /* no-op "success" */
    CHECK(T, gSDCardData.manifestPendingCount == 2u);
    recover();                                       /* no-op "success" too */
    CHECK(T, card_is(L("a")));
    CHECK(T, gSDCardData.manifestBytesSynced == (uint32_t)strlen(L("a")));
    sd_ResumeSessionManifest();
    CHECK(T, card_is(L("a") L("b") L("c")));
}
/* ...and a write after the failure makes the next sync real again, so the
 * records do not stay held for the rest of the session. */
static void s13_a_write_after_a_failed_sync_makes_the_next_sync_count(void) {
    const char* T = "s13_a_write_after_a_failed_sync_makes_the_next_sync_count";
    start(); append("a"); append("b");
    syncFailOnce = true; append("c"); append("d");   /* full: the sync fails */
    append("e");                                     /* lands, then syncs */
    CHECK(T, card_is(L("a") L("b") L("c") L("d") L("e")));
    CHECK(T, gSDCardData.manifestPendingCount == 0u);
    CHECK(T, gSDCardData.manifestUnheld == 0u);
}
/* audit r1 F2: a resume's trim is in the cache only. A second drop before it
 * is durable leaves the longer file, which is still ours. */
static void s14_a_second_drop_before_the_trim_is_durable_is_resumed(void) {
    const char* T = "s14_a_second_drop_before_the_trim_is_durable_is_resumed";
    start(); append("a"); periodic();
    dropped = true; syncLands = true; append("b"); append("c"); recover();
    dropped = false; syncLands = false;
    CHECK(T, card_is(L("a") L("b") L("c")));
    dropAfterOpen = true; shortPlan = 2;    /* gone again mid-rewrite */
    sd_ResumeSessionManifest();
    recover();
    dropped = false; shortPlan = 0; shortStage = 0;
    CHECK(T, card_is(L("a") L("b") L("c")));
    sd_ResumeSessionManifest();
    CHECK(T, gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID);
    CHECK(T, card_is(L("a") L("b") L("c")));
}
/* audit r1 census: with nothing durable, the file the create replaced can
 * still be on the card. It is not ours to keep, and nothing of ours is in it. */
static void s15_with_nothing_durable_the_replaced_file_is_recreated(void) {
    const char* T = "s15_with_nothing_durable_the_replaced_file_is_recreated";
    start();
    static const char old[] = "an older session's manifest, longer than ours: "
                              "D/x.csv,9,0x00000000\n";
    memcpy(card, old, sizeof(old) - 1u); cardLen = (int)sizeof(old) - 1; cardExists = true;
    append("a"); dropped = true; append("b"); recover(); dropped = false;
    sd_ResumeSessionManifest();
    CHECK(T, gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID);
    CHECK(T, card_is(L("a") L("b")));
}

/* audit r2: a record whose write failed before any byte landed leaves the
 * file unmodified, so the close is a no-op success. It must stay held. */
static void s16_a_record_that_never_landed_stays_held_through_a_noop_close(void) {
    const char* T = "s16_a_record_that_never_landed_stays_held_through_a_noop_close";
    start(); append("a"); periodic();
    dropped = true; shortPlan = 3; append("b");      /* nothing lands */
    recover();                                       /* no-op "success" */
    dropped = false; shortPlan = 0;
    CHECK(T, gSDCardData.manifestPendingCount == 1u);
    sd_ResumeSessionManifest();
    CHECK(T, card_is(L("a") L("b")));
}

/* audit r3: a write that fails part way is reported as -1, but the file has
 * grown. The close persists the longer file; the reopen must still claim it,
 * trim the fragment and rewrite. */
static void s17_bytes_a_failed_write_landed_are_counted(void) {
    const char* T = "s17_bytes_a_failed_write_landed_are_counted";
    start(); append("a"); periodic();
    append("b"); shortPlan = 4; append("c");   /* 7 B land, then -1 */
    CHECK(T, gSDCardData.manifestFragmentPending);
    CHECK(T, gSDCardData.manifestPendingCount == 2u);
    recover();                        /* the close persists the longer file */
    CHECK(T, card_is(L("a") L("b") "c,100,0"));
    shortPlan = 0; shortStage = 0;
    sd_ResumeSessionManifest();
    CHECK(T, gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID);
    CHECK(T, card_is(L("a") L("b") L("c")));
}

int main(void) {
    s1_durable_at_the_periodic_flush_or_a_full_queue();
    s2_drop_loses_a_record_and_the_resume_rewrites_it();
    s3_sync_that_landed_is_trimmed_not_duplicated();
    s4_missing_with_nothing_durable_is_recreated();
    s5_missing_after_records_were_durable_is_not_recreated();
    s6_longer_than_written_is_refused();
    s7_shorter_than_durable_is_refused();
    s8_fragment_a_close_persisted_is_trimmed_never_appended_onto();
    s9_overflow_is_reported_by_count();
    s10_a_terminated_short_rewrite_does_not_stop_the_rest();
    s11_records_after_a_fragment_are_held_for_the_resume();
    s12_a_success_after_a_failed_sync_confirms_nothing();
    s13_a_write_after_a_failed_sync_makes_the_next_sync_count();
    s14_a_second_drop_before_the_trim_is_durable_is_resumed();
    s15_with_nothing_durable_the_replaced_file_is_recreated();
    s16_a_record_that_never_landed_stays_held_through_a_noop_close();
    s17_bytes_a_failed_write_landed_are_counted();
    printf("%d scenario failure(s)\n", failures);
    return failures ? 1 : 0;
}
"""

# (name, function, anchor, replacement, scenario that must fail). A mutant may
# also carry EXTRA (function, anchor, replacement) edits as a sixth element:
# used where two independent guards each block the same outcome, to prove the
# second still works with the first removed.
WRITE_MARK = ("sd_WriteManifestRecord",
              "gSDCardData.manifestSyncUnconfirmed = true;", ";")
MUTANTS = [
    ("no_sync_when_full", "sd_AppendManifestLine",
     "sd_SyncManifest();", ";",
     "s1_durable_at_the_periodic_flush_or_a_full_queue"),
    ("sync_every_record", "sd_AppendManifestLine",
     "if (gSDCardData.manifestPendingCount >= SD_MANIFEST_PENDING_MAX)", "if (1)",
     "s1_durable_at_the_periodic_flush_or_a_full_queue"),
    ("record_not_held", "sd_AppendManifestLine",
     "sd_HoldManifestRecord(line, lineLen);", ";",
     "s2_drop_loses_a_record_and_the_resume_rewrites_it"),
    ("bytes_not_rebased", "sd_ResumeSessionManifest",
     "gSDCardData.manifestBytes = durable;", ";",
     "s2_drop_loses_a_record_and_the_resume_rewrites_it"),
    ("no_trim", "sd_ResumeSessionManifest",
     "if (placed && ((uint32_t)size > durable))", "if (0)",
     "s3_sync_that_landed_is_trimmed_not_duplicated"),
    ("no_recreate", "sd_ResumeSessionManifest",
     "? SYS_FS_FILE_OPEN_WRITE", "? SYS_FS_FILE_OPEN_READ_PLUS",
     "s4_missing_with_nothing_durable_is_recreated"),
    ("recreate_always", "sd_ResumeSessionManifest",
     ": SYS_FS_FILE_OPEN_READ_PLUS", ": SYS_FS_FILE_OPEN_WRITE",
     "s5_missing_after_records_were_durable_is_not_recreated"),
    ("recreate_only_if_missing", "sd_ResumeSessionManifest",
     "SYS_FS_HANDLE h = SYS_FS_FileOpen(",
     "SYS_FS_HANDLE h = SYS_FS_FileOpen(path, SYS_FS_FILE_OPEN_READ_PLUS); "
     "if ((h == SYS_FS_HANDLE_INVALID) && (durable == 0u)) "
     "h = SYS_FS_FileOpen(",
     "s15_with_nothing_durable_the_replaced_file_is_recreated"),
    ("no_upper_bound", "sd_ResumeSessionManifest",
     "&& ((uint32_t)size <= gSDCardData.manifestBytesClaim)", "",
     "s6_longer_than_written_is_refused"),
    ("bound_is_bytes_written", "sd_ResumeSessionManifest",
     "(uint32_t)size <= gSDCardData.manifestBytesClaim",
     "(uint32_t)size <= gSDCardData.manifestBytes",
     "s14_a_second_drop_before_the_trim_is_durable_is_resumed"),
    ("claim_not_raised", "sd_ManifestLanded",
     "gSDCardData.manifestBytesClaim = gSDCardData.manifestBytes;", ";",
     "s14_a_second_drop_before_the_trim_is_durable_is_resumed"),
    ("failed_sync_not_marked", "sd_SyncManifest",
     "gSDCardData.manifestSyncUnconfirmed = true;", ";",
     "s12_a_success_after_a_failed_sync_confirms_nothing"),
    ("sync_ignores_unconfirmed", "sd_SyncManifest",
     "else if (!gSDCardData.manifestSyncUnconfirmed)", "else",
     "s12_a_success_after_a_failed_sync_confirms_nothing"),
    ("close_ignores_unconfirmed", "sd_CloseSessionManifest",
     "&& !gSDCardData.manifestSyncUnconfirmed", "",
     "s12_a_success_after_a_failed_sync_confirms_nothing"),
    ("failed_write_not_marked", "sd_WriteManifestRecord",
     "gSDCardData.manifestSyncUnconfirmed = true;", ";",
     "s16_a_record_that_never_landed_stays_held_through_a_noop_close"),
    ("partial_not_reconciled", "sd_WriteManifestRecord",
     "if ((now > 0) && ((uint32_t)now > gSDCardData.manifestBytes))", "if (0)",
     "s17_bytes_a_failed_write_landed_are_counted"),
    ("write_keeps_unconfirmed", "sd_ManifestLanded",
     "gSDCardData.manifestSyncUnconfirmed = false;", ";",
     "s13_a_write_after_a_failed_sync_makes_the_next_sync_count"),
    ("no_lower_bound", "sd_ResumeSessionManifest",
     "&& ((uint32_t)size >= durable)", "",
     "s7_shorter_than_durable_is_refused"),
    ("close_durable_inside_fragment", "sd_CloseSessionManifest",
     "!gSDCardData.manifestFragmentPending", "1",
     "s8_fragment_a_close_persisted_is_trimmed_never_appended_onto", [WRITE_MARK]),
    ("sync_inside_fragment", "sd_SyncManifest",
     "|| gSDCardData.manifestFragmentPending", "|| 0",
     "s8_fragment_a_close_persisted_is_trimmed_never_appended_onto", [WRITE_MARK]),
    ("fragment_not_cleared", "sd_ResumeSessionManifest",
     "gSDCardData.manifestFragmentPending = false;", ";",
     "s8_fragment_a_close_persisted_is_trimmed_never_appended_onto"),
    ("overflow_uncounted", "sd_HoldManifestRecord",
     "gSDCardData.manifestUnheld++;", ";",
     "s9_overflow_is_reported_by_count"),
    ("fragment_skips_the_hold", "sd_AppendManifestLine",
     "sd_HoldManifestRecord(line, lineLen);",
     "if (gSDCardData.manifestFragmentPending) { return; } "
     "sd_HoldManifestRecord(line, lineLen);",
     "s11_records_after_a_fragment_are_held_for_the_resume"),
    ("rewrite_stops_at_short", "sd_ResumeSessionManifest",
     "rewritten++;", "rewritten++; } else { break;",
     "s10_a_terminated_short_rewrite_does_not_stop_the_rest"),
]


def compile_run(funcs, tries, pmax, workdir, tag, werror):
    text = (SCAFFOLD.replace("/*@@FUNCS@@*/", "\n\n".join(funcs[f] for f in FUNCS))
            .replace("/*@@TRIES@@*/", str(tries)).replace("/*@@PMAX@@*/", str(pmax)))
    src = os.path.join(workdir, "m1422_%s.c" % tag)
    exe = os.path.join(workdir, "m1422_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cmd = [os.environ.get("CC", "gcc"), "-std=gnu11", "-O0", "-Wall", "-Wextra",
           "-Wno-unused-function", "-o", exe, src]
    if werror:
        cmd.insert(1, "-Werror")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    return rp.returncode, rp.stdout


def wiring(code):
    problems = []
    if not re.search(r"\(gSDCardData\.manifestBytesSynced\s*==\s*0u\)\s*\|\|\s*"
                     r"\(mst\.fsize\s*<=\s*gSDCardData\.manifestBytesClaim\)", code):
        problems.append("W1: the ownership gate no longer claims a SHORT manifest, "
                        "or one longer than written that our own writes can leave "
                        "((manifestBytesSynced == 0u) || (mst.fsize <= "
                        "manifestBytesClaim))")
    if re.search(r"mst\.fsize\s*==\s*gSDCardData\.manifestBytes", code):
        problems.append("W1: an exact-size ownership test is back")
    opener = extract_fn(code, "sd_OpenSessionManifest")
    if not re.search(r"manifestOwnedBySession\s*=\s*true;\s*gSDCardData\.manifestBytes"
                     r"\s*=\s*0;\s*sd_ManifestDurableAt\(0u\);", opener):
        problems.append("W2: creating the manifest does not reset the durable "
                        "boundary and held records")
    if not re.search(r"manifestLines\s*=\s*0;\s*gSDCardData\.manifestFragmentPending"
                     r"\s*=\s*false;\s*sd_ManifestDurableAt\(0u\);", code):
        problems.append("W3: the session-end reset does not reset the durable "
                        "boundary and held records")
    if not re.search(r"gSDCardData\.lastFlushMillis\s*=\s*currentMillis;\s*"
                     r"xSemaphoreGive\(gSDCardData\.wMutex\);\s*sd_SyncManifest\(\);",
                     code):
        problems.append("W4: the periodic flush no longer syncs the manifest after "
                        "the data file's sync succeeded")
    return problems


def run(out):
    code = strip_comments(read(SDMGR))
    funcs = {f: extract_fn(code, f) for f in FUNCS}
    tries = define_int(code, "SD_MANIFEST_WRITE_TRIES")
    pmax = define_int(code, "SD_MANIFEST_PENDING_MAX")
    if pmax != 2:
        raise Refused("SD_MANIFEST_PENDING_MAX is %d; s9's overflow expects 2" % pmax)
    failed = []
    with tempfile.TemporaryDirectory() as wd:
        rc, so = compile_run(funcs, tries, pmax, wd, "base", True)
        print(so.strip().splitlines()[-1] if so.strip() else "(no output)")
        if rc != 0:
            print(so)
            failed.append("behaviour: the real manifest functions fail a scenario")
        for m in MUTANTS:
            name, fn, old, new, must = m[:5]
            edits = [(fn, old, new)] + list(m[5] if len(m) > 5 else [])
            mf = dict(funcs)
            bad = None
            for efn, eold, enew in edits:
                if mf[efn].count(eold) != 1:
                    bad = "mutant %s: anchor found %d times in %s" % (
                        name, mf[efn].count(eold), efn)
                    break
                mf[efn] = mf[efn].replace(eold, enew)
            if bad:
                failed.append(bad)
                continue
            rc, so = compile_run(mf, tries, pmax, wd, name, False)
            if rc == 0 or ("[FAIL] %s:" % must) not in so:
                failed.append("mutant %s survived (or missed %s)" % (name, must))
            else:
                print("mutant %s killed (%s)" % (name, must))
    failed.extend(wiring(code))
    if out:
        with open(out, "w", encoding="utf-8") as fh:
            fh.write("#!/bin/sh\n# generated by check_1422_manifest_rewrite.py\n"
                     "exit %d\n" % (1 if failed else 0))
        os.chmod(out, 0o755)
    for f in failed:
        print("[FAIL] " + f)
    print("check_1422_manifest_rewrite: %s" % ("FAIL" if failed else "PASS"))
    return 1 if failed else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", help="write a runner script that replays the verdict")
    a = ap.parse_args()
    try:
        return run(a.out)
    except Refused as e:
        print("[FAIL] refused: %s" % e)
        return 1


if __name__ == "__main__":
    sys.exit(main())
