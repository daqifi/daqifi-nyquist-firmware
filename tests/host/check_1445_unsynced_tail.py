#!/usr/bin/env python3
"""#1445: bytes written to a stream file since its last real sync are counted
as dropped when the file is closed without reaching the card, and a healthy
recording counts nothing.

BEHAVIOUR. sd_card_manager.c is not host-compilable, so this extracts the REAL
helpers (sd_NoteStreamWrite .. sd_BookUnsyncedTail) and runs them against a
fake file layer modelled on FatFs's f_sync (ff.c):
  - a write sets "modified"; a sync with nothing modified does no I/O and
    returns OK, card or not; a close is a sync;
  - a failed directory write CLEARS "modified" (so the next sync is that
    no-op), but a failed data-sector write returns early and leaves it set (so
    the next sync really retries).
Each case states the bytes the card holds and the bytes booked.

WIRING, on comment-stripped source:
  W1  the stream file is synced only through sd_SyncStreamFile;
  W2  every raw close of fileHandle sits in a read or CRC path, by count;
  W3  every sd_CloseStreamFile site books the tail after the handle is given
      up, except the rotation's failure arm, which keeps the handle;
  W4  the unmount and the rotation book BEFORE the manifest record;
  W5  SDCardWrite and the header write report the bytes that landed;
  W6  the open resets both fields before the header is written.

WHAT A CORRECT CHANGE WILL BREAK: renaming a helper or a field, or adding a
close site. Update the pin in the same PR; do not delete it.

usage: check_1445_unsynced_tail.py [--out BIN]
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import strip_comments   # noqa: E402
from check_1422_remount_step import read, Refused         # noqa: E402
from check_1422_manifest_rewrite import extract_fn, SDMGR  # noqa: E402

FUNCS = ["sd_NoteStreamWrite", "sd_NoteStreamSync", "sd_SyncStreamFile",
         "sd_CloseStreamFile", "sd_BookUnsyncedTail"]
RAW_CLOSES = 8        # 7 read/CRC sites + the one inside sd_CloseStreamFile

HEAD = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
typedef intptr_t SYS_FS_HANDLE;
typedef enum { SYS_FS_RES_SUCCESS = 0, SYS_FS_RES_FAILURE = -1 } SYS_FS_RESULT;
#define LOG_E(...) ((void)0)
static struct { SYS_FS_HANDLE fileHandle; bool fileRecordIsPrefix;
                bool fileSyncFailed; uint32_t fileUnsyncedBytes; } gSDCardData;
static uint32_t booked; static int reports;
static void Streaming_ReportSdDiscard(size_t n) { booked += (uint32_t)n; reports++; }

/* one file: `size` as FatFs holds it, `card` as the directory entry holds it */
static uint32_t size, card; static bool modified;
enum { OK_, DIR_FAILS, DATA_FAILS, LANDS_BUT_FAILS, CLOSE_FAILS } ;
static int plan;                       /* how the next I/O behaves */
static SYS_FS_RESULT f_sync_(void) {
    if (!modified) { return SYS_FS_RES_SUCCESS; }
    if (plan == DATA_FAILS) { return SYS_FS_RES_FAILURE; }     /* flag kept */
    modified = false;                                          /* ff.c */
    if (plan == DIR_FAILS) { return SYS_FS_RES_FAILURE; }
    card = size;
    return (plan == LANDS_BUT_FAILS) ? SYS_FS_RES_FAILURE : SYS_FS_RES_SUCCESS;
}
static SYS_FS_RESULT SYS_FS_FileSync(SYS_FS_HANDLE h) { (void)h; return f_sync_(); }
static SYS_FS_RESULT SYS_FS_FileClose(SYS_FS_HANDLE h) {
    (void)h;
    return (plan == CLOSE_FAILS) ? SYS_FS_RES_FAILURE : f_sync_();
}
"""

TAIL = r"""
static int bad;
static void open_(void) {              /* what OPEN_FILE does (W6) */
    size = card = 0u; modified = false; plan = OK_;
    gSDCardData.fileRecordIsPrefix = false;
    gSDCardData.fileUnsyncedBytes = 0u; gSDCardData.fileSyncFailed = false;
}
static void W(uint32_t n) { size += n; if (n) { modified = true; } sd_NoteStreamWrite(n); }
static SYS_FS_RESULT S(int p) { plan = p; return sd_SyncStreamFile(); }
static SYS_FS_RESULT C(int p) { plan = p; return sd_CloseStreamFile(); }
static void start(void) { booked = 0u; reports = 0; open_(); }
static void is_(const char* name, uint32_t wantBooked, uint32_t wantCard, int wantReports) {
    bool mark = wantBooked != 0u;
    if (booked != wantBooked || card != wantCard || reports != wantReports
            || gSDCardData.fileRecordIsPrefix != mark) {
        printf("FAIL %s: booked %u (want %u), card %u (want %u), reports %d (want %d), mark %d\n",
               name, booked, wantBooked, card, wantCard, reports, wantReports,
               (int)gSDCardData.fileRecordIsPrefix);
        bad++;
    }
}
int main(void) {
    /* healthy: nothing may be booked */
    start(); W(118); C(OK_); sd_BookUnsyncedTail();
    is_("header-only part, closed with no sync first", 0, 118, 0);
    start(); W(4096); S(OK_); W(512); C(OK_); sd_BookUnsyncedTail();
    is_("chunk written after the periodic sync, then only a close", 0, 4608, 0);
    start(); W(9000); S(OK_); C(OK_); sd_BookUnsyncedTail();
    is_("sync then close", 0, 9000, 0);
    start(); C(OK_); sd_BookUnsyncedTail();
    is_("empty part", 0, 0, 0);
    start(); W(2000); S(DIR_FAILS); W(500); S(OK_); C(OK_); sd_BookUnsyncedTail();
    is_("a failed sync, then a write and a sync that works", 0, 2500, 0);
    start(); W(2000); S(DIR_FAILS); W(500); C(OK_); sd_BookUnsyncedTail();
    is_("a failed sync, then a write and a close that works", 0, 2500, 0);
    /* measured on hardware, #1445: the close returns OK after a failed sync */
    start(); W(92160); S(OK_); W(1536);
    if (S(DIR_FAILS) != SYS_FS_RES_FAILURE || C(DIR_FAILS) != SYS_FS_RES_SUCCESS) {
        printf("FAIL the fake no longer reproduces the measured results\n"); bad++;
    }
    sd_BookUnsyncedTail();
    is_("card lost: sync fails, close OK", 1536, 92160, 1);
    start(); W(92160); S(OK_); W(3072); S(DATA_FAILS); C(DATA_FAILS); sd_BookUnsyncedTail();
    is_("card lost: sync and close both fail", 3072, 92160, 1);
    start(); W(4096); S(OK_); W(1024); W(512); S(DIR_FAILS); C(OK_); sd_BookUnsyncedTail();
    is_("two writes since the last good sync", 1536, 4096, 1);
    start(); W(8192); C(DIR_FAILS); sd_BookUnsyncedTail();
    is_("the close fails with no sync before it", 8192, 0, 1);
    start(); W(4096); S(OK_); S(DIR_FAILS); C(OK_); sd_BookUnsyncedTail();
    is_("nothing written since the last good sync", 0, 4096, 0);
    start(); W(4096); S(OK_); W(100); S(DIR_FAILS); S(OK_); C(OK_); sd_BookUnsyncedTail();
    is_("a second sync that did nothing does not clear it", 100, 4096, 1);
    /* rotation: the close fails and keeps the handle, the unmount closes it */
    start(); W(4096); S(OK_); W(700); S(DIR_FAILS); C(CLOSE_FAILS); C(OK_); sd_BookUnsyncedTail();
    is_("a rotation close that fails, then the unmount: once", 700, 4096, 1);
    start(); W(4096); S(OK_); C(CLOSE_FAILS); C(OK_); sd_BookUnsyncedTail();
    is_("the same with everything already synced", 0, 4096, 0);
    /* booked once, and the next part starts clean */
    start(); W(600); S(DIR_FAILS); C(OK_); sd_BookUnsyncedTail(); sd_BookUnsyncedTail();
    is_("booked twice for one file", 600, 0, 1);
    open_(); W(50); C(OK_); sd_BookUnsyncedTail();
    if (booked != 600u || gSDCardData.fileRecordIsPrefix) {
        printf("FAIL the next part inherits the last one's loss\n"); bad++;
    }
    /* the stated upper bound: on the card, and still booked */
    start(); W(300); S(LANDS_BUT_FAILS); C(OK_); sd_BookUnsyncedTail();
    is_("upper bound: the sync landed but reported failure", 300, 300, 1);
    start(); W(300); S(DATA_FAILS); C(OK_); sd_BookUnsyncedTail();
    is_("upper bound: the close's retry really worked", 300, 300, 1);
    printf("%s (%d failure(s))\n", bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}
"""

# (name, old, new), applied to the extracted helpers
BEHAVIOUR = [
    ("a good close does not count as a sync (the first design)",
     "SYS_FS_FileClose(gSDCardData.fileHandle);\n    sd_NoteStreamSync(result);",
     "SYS_FS_FileClose(gSDCardData.fileHandle);"),
    ("a success after a failure is trusted", "else if (!gSDCardData.fileSyncFailed)",
     "else"),
    ("a failure is not remembered", "gSDCardData.fileSyncFailed = true;", ";"),
    ("a write does not clear the failure", "gSDCardData.fileSyncFailed = false;", ";"),
    ("a sync's result is ignored",
     "SYS_FS_FileSync(gSDCardData.fileHandle);\n    sd_NoteStreamSync(result);",
     "SYS_FS_FileSync(gSDCardData.fileHandle);"),
    ("writes are not counted", "gSDCardData.fileUnsyncedBytes += written;", ";"),
    ("only the last write is counted", "fileUnsyncedBytes += written",
     "fileUnsyncedBytes = written"),
    ("a good sync does not clear the count",
     "} else if (!gSDCardData.fileSyncFailed) {\n        gSDCardData.fileUnsyncedBytes = 0u;",
     "} else if (!gSDCardData.fileSyncFailed) {\n        ;"),
    ("booked again for the same file",
     "= gSDCardData.fileUnsyncedBytes;\n    gSDCardData.fileUnsyncedBytes = 0u;",
     "= gSDCardData.fileUnsyncedBytes;"),
    ("the record is not marked", "gSDCardData.fileRecordIsPrefix = true;", ";"),
    ("the record is always marked", "if (lost > 0u) {",
     "gSDCardData.fileRecordIsPrefix = true; if (lost > 0u) {"),
    ("the loss is not reported", "Streaming_ReportSdDiscard(lost);", ";"),
    ("an empty loss is reported", "if (lost > 0u) {",
     "if (lost == 0u) { Streaming_ReportSdDiscard(0u); } if (lost > 0u) {"),
]


def helpers(code):
    return "\n\n".join(extract_fn(code, f) for f in FUNCS)


def build_and_run(body, out):
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "t.c")
        with open(c, "w") as f:
            f.write(HEAD + body + TAIL)
        r = subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-function", "-o", out, c],
                           capture_output=True, text=True)
        if r.returncode:
            raise Refused("does not compile:\n" + r.stderr[-2000:])
        r = subprocess.run([out], capture_output=True, text=True, timeout=20)
        return r.returncode, r.stdout


def wiring(code):
    """-> list of problems, on comment-stripped source."""
    bad = []
    flat = re.sub(r"\s+", " ", code)
    if flat.count("SYS_FS_FileSync(gSDCardData.fileHandle)") != 1:
        bad.append("W1: the stream file is synced outside sd_SyncStreamFile")
    if flat.count("sd_SyncStreamFile();") != 4:
        bad.append("W1: expected 4 sd_SyncStreamFile call sites")
    if flat.count("SYS_FS_FileClose(gSDCardData.fileHandle)") != RAW_CLOSES:
        bad.append("W2: the number of raw closes of fileHandle changed")
    # ProcessState's stream closes, each with the text up to the next one
    body = flat[flat.index("sd_BookUnsyncedTail(void) {") + 30:]
    sites = [m.start() for m in re.finditer(r"sd_CloseStreamFile\(\)", body)]
    if len(sites) != 4:
        bad.append("W3: expected 4 sd_CloseStreamFile call sites, found %d" % len(sites))
    for n, at in enumerate(sites):
        after = body[at:at + 1500]
        give = after.find("gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;")
        if not re.match(r"gSDCardData\.fileHandle = SYS_FS_HANDLE_INVALID; "
                        r"sd_BookUnsyncedTail\(\);", after[give:] if give >= 0 else ""):
            bad.append("W3: close site %d does not book as it gives the handle up" % n)
        if "Error closing file before rotation" in after[:300]:
            arm = after[:after.find("break;")]
            if "sd_BookUnsyncedTail" in arm:
                bad.append("W3: the rotation's failure arm books, and so will the unmount")
    if body.count("sd_BookUnsyncedTail();") != 4:
        bad.append("W3: expected 4 booking sites")
    recs = [m.start() for m in re.finditer(r"sd_AppendManifestLine\(\);", body)]
    if len(recs) != 2 or any(
            body.rfind("sd_BookUnsyncedTail();", 0, r)
            < body.rfind("sd_CloseStreamFile()", 0, r) for r in recs):
        bad.append("W4: a manifest record is written before its file's tail is booked")
    if not re.search(r"CRC32_Update\(gSDCardData\.fileCrcRunning, src, folded\); "
                     r"sd_NoteStreamWrite\(\(uint32_t\)folded\);", flat):
        bad.append("W5: SDCardWrite does not report what landed")
    if not re.search(r"gSDCardData\.currentFileBytes \+= \(uint32_t\)hdrWritten; "
                     r"sd_NoteStreamWrite\(\(uint32_t\)hdrWritten\);", flat):
        bad.append("W5: the header write is not reported")
    if flat.count("sd_NoteStreamWrite((uint32_t)") != 2:
        bad.append("W5: expected 2 write reports")
    reset = flat.find("gSDCardData.totalBytesFlushPending = 0; "
                      "gSDCardData.fileUnsyncedBytes = 0u; "
                      "gSDCardData.fileSyncFailed = false;")
    if not 0 <= reset < flat.find("sd_NoteStreamWrite((uint32_t)hdrWritten)"):
        bad.append("W6: the open does not reset the count before the header")
    return bad


# (name, old, new, which occurrence), applied to the whole source
WIRING = [
    ("W1", "int syncResult = sd_SyncStreamFile();",
     "int syncResult = SYS_FS_FileSync(gSDCardData.fileHandle);", 0),
    ("W2", "(sd_CloseStreamFile() == SYS_FS_RES_FAILURE)",
     "(SYS_FS_FileClose(gSDCardData.fileHandle) == SYS_FS_RES_FAILURE)", 0),
    ("W3", "                sd_BookUnsyncedTail();", "                ;", 0),
    ("W3", "                    sd_BookUnsyncedTail();", "                    ;", 2),
    ("W3", 'sd_AbandonRotationWindow("file close failed");',
     'sd_BookUnsyncedTail(); sd_AbandonRotationWindow("file close failed");', 0),
    ("W4", "gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;\n                sd_BookUnsyncedTail();",
     "sd_AppendManifestLine(); gSDCardData.fileHandle = SYS_FS_HANDLE_INVALID;\n"
     "                sd_BookUnsyncedTail();", 0),
    ("W5", "sd_NoteStreamWrite((uint32_t)folded);", ";", 0),
    ("W5", "sd_NoteStreamWrite((uint32_t)hdrWritten);", ";", 0),
    ("W6", "gSDCardData.fileUnsyncedBytes = 0u;\n                gSDCardData.fileSyncFailed = false;",
     ";", 0),
]


def replace_nth(text, old, new, nth):
    at = -1
    for _ in range(nth + 1):
        at = text.find(old, at + 1)
        if at < 0:
            raise Refused("mutant anchor not found: %r" % old[:60])
    return text[:at] + new + text[at + len(old):]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out")
    a = ap.parse_args()
    code = re.sub(r"[ \t]+\n", "\n", strip_comments(read(SDMGR)).replace("\r\n", "\n"))
    body = helpers(code)
    problems = list(wiring(code))
    with tempfile.TemporaryDirectory() as d:
        exe = a.out or os.path.join(d, "t")
        rc, text = build_and_run(body, os.path.abspath(exe))
        sys.stdout.write(text)
        if rc:
            problems.append("a behaviour case failed")
        if not problems:
            for name, old, new in BEHAVIOUR:
                if body.count(old) != 1:
                    problems.append("mutant anchor x%d: %s" % (body.count(old), name))
                    continue
                rc, text = build_and_run(body.replace(old, new), os.path.join(d, "m"))
                if rc != 1 or "FAIL " not in text:
                    problems.append("behaviour mutant survived: " + name)
            for want, old, new, nth in WIRING:
                got = wiring(replace_nth(code, old, new, nth))
                if not any(g.startswith(want + ":") for g in got):
                    problems.append("wiring mutant survived: %s %r" % (want, old[:50]))
    for p in problems:
        print("FAIL:", p)
    if problems:
        if a.out and os.path.exists(a.out):
            os.remove(a.out)
        return 1
    print("check_1445: cases pass; %d behaviour and %d wiring mutants killed"
          % (len(BEHAVIOUR), len(WIRING)))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Refused as e:
        print("REFUSED:", e)
        sys.exit(1)
