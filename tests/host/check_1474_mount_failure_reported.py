#!/usr/bin/env python3
"""#1474: an SD operation whose card mount FAILED reports it.

A failed mount ends in the SD manager's ERROR state, which signals "completed"
with lastOperationSuccess false. Before the fix SD:LISt? never read that flag
(an empty reply, no error), and an untagged SD:GET got neither a terminator nor
an error from any failure before its file was open, so the host waited for a
marker that never came. Only the failed OPEN did both (#914).

The fix: SD:LISt? pushes -200 when the completed operation failed, and the four
ways a GET fails before data -- mount retries exhausted, an unsupported
filesystem, a failed drive select, a failed open -- all end through ONE helper,
sd_get_fail_before_open(), which latches the error for the issuing transport
and then terminates the reply.

The power-up race that shows this on hardware stops reaching the result path
once #1439 (fw PR #1475) refuses SD operations until the device is powered, so
the hardware companion (daqifi-python-test-suite test_1474) then guards only
"never silent". This check keeps the fix itself guarded, by BEHAVIOUR:

  H   the REAL sd_get_fail_before_open(), compiled against the REAL mode,
      reply-target and end-reason enums and the REAL eofMarker: for a READ it
      latches (code, target, generation) and THEN terminates -- an untagged
      GET with eofMarker, a tagged one with SD_GET_END_OPEN; for every other
      mode, and with no settings, it does nothing.
  A1-A4  each failure ARM, extracted from sd_card_manager.c by the block that
      encloses its own log line and compiled with the REAL helper: run with a
      READ armed, it must latch the expected code and terminate, leave the
      mode NONE and the state ERROR. A call placed after the mode is cleared
      reaches a helper that no longer sees a READ, so ordering is behaviour
      here, not a source pattern. Run with LIST / WRITE / GET_SPACE armed, it
      must not latch or terminate anything.
  L   the SD:LISt? fragment between the completion wait's timeout branch and
      the success path, extracted from SCPI_StorageSDListDir and compiled
      against the REAL Util/SdReplyFraming.h. The completion token and the
      result are shared between operations (#1477 audit, xhigh), so a false
      result alone does not mean THIS listing failed; this listing's #1399
      record decides. Each record is computed from the bytes LIST_DIR really
      sends (the REAL SD_LIST_END_OK literal):
        (iii) its own mount failure, nothing delivered: exactly one -200,
              line state untouched;
        (ii)  an EMPTY-directory listing (the marker alone) + a foreign
              failure: the success path, nothing pushed;
        (i)   a listing with entries + a foreign failure: the same;
        an aborted listing (ends on LF, no marker) + a foreign failure: the
              same -- delivered is the test, not the line state;
      and it must read THIS listing's generation.
  W1-W3  the premises the L records rest on, from sd_card_manager.c: the end
      marker is sent by the walk for every result but ABORTED (an empty
      directory included), in LIST mode -- the only mode DataReadyCB records
      -- by the callback LIST_DIR walks with.

--self-test applies one mutant per guarded property to the REAL sources and
requires each to be reported (dropping the helper call from each arm, moving
it after the mode is cleared, latching after terminating, leaving a READ armed
on the drive-select path, reading any false result as this listing's,
reading an own failure as delivered, reading another listing's record,
dropping the LISt? check, and breaking each of W1-W3).

What this does NOT prove: that the four arms are the only failures before a
GET's data. That enumeration is the PR's (#1474 census), and the hardware
companion exercises the mount arm end to end.

Usage: check_1474_mount_failure_reported.py [--out DIR] | --self-test
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                          function_span)

SRC = os.path.join(HERE, os.pardir, os.pardir, "firmware", "src")
SDMGR = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.c")
SDMGR_H = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.h")
FRAME_H = os.path.join(SRC, "services", "sd_card_services", "sd_get_frame.h")
SCPI_SD = os.path.join(SRC, "services", "SCPI", "SCPIStorageSD.c")

HELPER = "sd_get_fail_before_open"
LIST_FN = "SCPI_StorageSDListDir"

# Each arm is the innermost block that encloses its own log line.
ARMS = (
    ("A1", '"[SD] Mount failed after %d attempts', "SD_ASYNC_ERR_MASS_STORAGE"),
    ("A2", '"[SD] Unsupported filesystem', "SD_ASYNC_ERR_MASS_STORAGE"),
    ("A3", '"[%s:%d]Error Setting SD Card drive"', "SD_ASYNC_ERR_MASS_STORAGE"),
    ("A4", '"[%s:%d]Failed to open SD Card file for reading',
     "SdAsyncErrorForFsError(openFsError)"),
)


class Refused(Exception):
    pass


def read(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        return fh.read().replace("\r\n", "\n")


def enum_block(code, typename, path):
    m = re.search(r"typedef\s+enum\s*\{[^}]*\}\s*%s\s*;" % re.escape(typename),
                  code)
    if not m:
        raise Refused("no typedef enum %s in %s" % (typename, path))
    return m.group(0)


def define(code, name, path):
    m = re.search(r"^\s*#\s*define\s+%s\s+(\S[^\n]*)$" % re.escape(name), code,
                  re.M)
    if not m:
        raise Refused("no #define %s in %s" % (name, path))
    return "#define %s %s" % (name, m.group(1).strip())


def enclosing_block(code, anchor, label):
    """The innermost `{ ... }` (braces included) that encloses the ONE
    occurrence of `anchor` in comment-stripped `code`."""
    n = code.count(anchor)
    if n != 1:
        raise Refused("%s: anchor %r found %d times" % (label, anchor, n))
    at = code.index(anchor)
    depth, i = 0, at
    while i > 0:
        i -= 1
        if code[i] == "}":
            depth += 1
        elif code[i] == "{":
            if depth == 0:
                break
            depth -= 1
    else:
        raise Refused("%s: no block encloses the anchor" % label)
    start, depth, j = i, 0, i
    while j < len(code):
        if code[j] == "{":
            depth += 1
        elif code[j] == "}":
            depth -= 1
            if depth == 0:
                return code[start:j + 1]
        j += 1
    raise Refused("%s: unbalanced block" % label)


def helper_def(code):
    span = function_span(code, HELPER)
    if span is None:
        raise Refused("no definition of %s" % HELPER)
    m = re.search(r"static\s+void\s+%s\s*\(" % HELPER, code)
    if not m:
        raise Refused("%s is not `static void %s(`" % (HELPER, HELPER))
    return code[m.start():span[1] + 1]


def list_fragment(code):
    """The code between the end of the completion wait's timeout branch and
    the success path's first line, in SCPI_StorageSDListDir."""
    span = function_span(code, LIST_FN)
    if span is None:
        raise Refused("no definition of %s" % LIST_FN)
    body = code[span[0]:span[1]]
    m = re.search(r"if\s*\(\s*!\s*sd_card_manager_WaitForCompletionPumped\s*\(",
                  body)
    if not m:
        raise Refused("%s: no `if (!sd_card_manager_WaitForCompletionPumped(`"
                      % LIST_FN)
    k = body.index("{", m.end())
    depth, j = 0, k
    while j < len(body):
        if body[j] == "{":
            depth += 1
        elif body[j] == "}":
            depth -= 1
            if depth == 0:
                break
        j += 1
    end = body.find("context->line_open = TRUE;", j)
    if end < 0:
        raise Refused("%s: no `context->line_open = TRUE;` after the wait"
                      % LIST_FN)
    return body[j + 1:end]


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

#define LOG_E(...) ((void)0)
#define pdMS_TO_TICKS(x) (x)
#define SD_MOUNT_RETRY_DELAY_MS 1
static void vTaskDelay(int t) { (void)t; }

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
    bool discMounted;
    int currentProcessState;
    char filePath[64];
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
    char b[64]; snprintf(b, sizeof b, "D%%d:%%.*s;", (int)m, (int)len,
                         (const char *)buf); note(b); return len;
}
static void Streaming_SdInterfaceReleased(void) { note("R;"); }
static int openFsError = 7;
static int32_t SdAsyncErrorForFsError(int e) { return -1000 - e; }

%(helper)s

%(arms)s

static int fails;
static void expect(const char *label, bool ok, const char *detail) {
    printf("%%s %%s%%s%%s\n", ok ? "ok  " : "FAIL", label, ok ? "" : ": ",
           ok ? "" : detail);
    if (!ok) fails++;
}

static void arm_with(sd_card_manager_mode_t mode, bool tagged) {
    memset(&gSDCardData, 0, sizeof gSDCardData);
    gSDCardData.currentProcessState = -1;
    gSettings.mode = mode;
    gSettings.enable = true;
    gSettings.replyTarget = SD_CARD_REPLY_WIFI_TCP;
    gSettings.replyGeneration = 42u;
    gSettings.opGetTagValid = tagged;
    gLog[0] = '\0';
}

static void run_arm(const char *label, void (*fn)(void), int32_t code,
                    bool disarms_others) {
    char want[160], name[96];
    for (int tagged = 0; tagged < 2; tagged++) {
        arm_with(SD_CARD_MANAGER_MODE_READ, tagged);
        fn();
        if (tagged)
            snprintf(want, sizeof want, "L%%ld/%%d/42;E%%d;", (long)code,
                     (int)SD_CARD_REPLY_WIFI_TCP, (int)SD_GET_END_OPEN);
        else
            snprintf(want, sizeof want, "L%%ld/%%d/42;D%%d:%%s;", (long)code,
                     (int)SD_CARD_REPLY_WIFI_TCP,
                     (int)SD_CARD_MANAGER_MODE_READ, eofMarker);
        snprintf(name, sizeof name, "%%s %%s GET: latch, then terminate",
                 label, tagged ? "tagged" : "untagged");
        expect(name, strcmp(gLog, want) == 0, gLog);
        snprintf(name, sizeof name, "%%s %%s GET: disarmed", label,
                 tagged ? "tagged" : "untagged");
        expect(name, gSettings.mode == SD_CARD_MANAGER_MODE_NONE, "mode left set");
        snprintf(name, sizeof name, "%%s %%s GET: state ERROR", label,
                 tagged ? "tagged" : "untagged");
        expect(name, gSDCardData.currentProcessState ==
               SD_CARD_MANAGER_PROCESS_STATE_ERROR, "state not ERROR");
    }
    const sd_card_manager_mode_t others[] = {SD_CARD_MANAGER_MODE_LIST_DIRECTORY,
                                             SD_CARD_MANAGER_MODE_WRITE,
                                             SD_CARD_MANAGER_MODE_GET_SPACE};
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        arm_with(others[i], false);
        fn();
        snprintf(name, sizeof name, "%%s mode %%d: no latch, no terminator",
                 label, (int)others[i]);
        expect(name, strchr(gLog, 'L') == NULL && strchr(gLog, 'D') == NULL &&
               strchr(gLog, 'E') == NULL, gLog);
        if (!disarms_others) {
            snprintf(name, sizeof name, "%%s mode %%d: mode kept (retry)",
                     label, (int)others[i]);
            expect(name, gSettings.mode == others[i], "mode cleared");
        }
    }
}

int main(void) {
    char name[96];
    /* H: the helper alone. */
    arm_with(SD_CARD_MANAGER_MODE_READ, false);
    sd_get_fail_before_open(-250);
    {
        char want[128];
        snprintf(want, sizeof want, "L-250/%%d/42;D%%d:%%s;",
                 (int)SD_CARD_REPLY_WIFI_TCP, (int)SD_CARD_MANAGER_MODE_READ,
                 eofMarker);
        expect("H untagged READ: latch, then eofMarker", strcmp(gLog, want) == 0,
               gLog);
    }
    arm_with(SD_CARD_MANAGER_MODE_READ, true);
    sd_get_fail_before_open(-250);
    {
        char want[64];
        snprintf(want, sizeof want, "L-250/%%d/42;E%%d;",
                 (int)SD_CARD_REPLY_WIFI_TCP, (int)SD_GET_END_OPEN);
        expect("H tagged READ: latch, then FAILED open", strcmp(gLog, want) == 0,
               gLog);
    }
    for (int m = 0; m <= (int)SD_CARD_MANAGER_MODE_COMPUTE_CRC; m++) {
        if (m == (int)SD_CARD_MANAGER_MODE_READ) continue;
        arm_with((sd_card_manager_mode_t)m, false);
        sd_get_fail_before_open(-250);
        snprintf(name, sizeof name, "H mode %%d: nothing", m);
        expect(name, gLog[0] == '\0', gLog);
    }
    gpSDCardSettings = NULL;
    gLog[0] = '\0';
    sd_get_fail_before_open(-250);
    expect("H no settings: nothing", gLog[0] == '\0', gLog);
    gpSDCardSettings = &gSettings;

%(arm_runs)s
    printf("%%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""

LIST_SCAFFOLD = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "Util/SdReplyFraming.h"
typedef int scpi_result_t;
#define SCPI_RES_OK 1
#define SCPI_RES_ERR -1
#define SCPI_ERROR_EXECUTION_ERROR (-200)
#define LOG_E(...) ((void)0)
%(end_ok)s
typedef struct { bool line_open, unit_output, msg_payload; } scpi_t;
#define THIS_GEN 0x2Au
static bool gLast;
static int gPushes, gCode, gCloses;
static uint32_t gWord, gClosedGen;
static bool sd_card_manager_GetLastOperationResult(void) { return gLast; }
static void SCPI_ErrorPush(scpi_t *c, int code) { (void)c; gPushes++; gCode = code; }
/* The #1399 record of THIS listing, as the SD task would have left it. */
static uint32_t sd_reply_FramingClose(uint32_t gen) {
    gCloses++; gClosedGen = gen; return gWord;
}
static scpi_result_t fragment(scpi_t *context) {
    scpi_result_t result = 99;
    const uint32_t framingGen = THIS_GEN;
    (void)context; (void)framingGen;
%(fragment)s
    result = SCPI_RES_OK;
__exit_point:
    return result;
}
static int fails;
static void expect(const char *l, bool ok) {
    printf("%%s %%s\n", ok ? "ok  " : "FAIL", l);
    if (!ok) fails++;
}
/* The word the SD task publishes after the transport accepted `s` whole. */
static uint32_t after(uint32_t before, const char *s) {
    return SdReplyFraming_AfterAttempt(before | SD_REPLY_FRAMING_BUSY, s,
                                       strlen(s));
}
static void run(const char *label, bool last, uint32_t word, bool want_err) {
    char b[160];
    scpi_t c = {false, false, false};
    gLast = last; gWord = word; gPushes = 0; gCloses = 0; gClosedGen = 0;
    scpi_result_t r = fragment(&c);
    if (want_err) {
        snprintf(b, sizeof b, "%%s: an error result, exactly one -200", label);
        expect(b, r == SCPI_RES_ERR && gPushes == 1 &&
               gCode == SCPI_ERROR_EXECUTION_ERROR);
        snprintf(b, sizeof b, "%%s: line state untouched", label);
        expect(b, !c.line_open && !c.unit_output && !c.msg_payload);
    } else {
        snprintf(b, sizeof b, "%%s: the success path, nothing pushed", label);
        expect(b, r == SCPI_RES_OK && gPushes == 0);
    }
    if (!last) {
        snprintf(b, sizeof b, "%%s: read THIS listing's record", label);
        expect(b, gCloses == 1 && gClosedGen == THIS_GEN);
    }
}
int main(void) {
    const uint32_t g = (uint32_t)THIS_GEN << SD_REPLY_FRAMING_GEN_SHIFT;
    /* (iii) the listing's OWN mount failure: LIST_DIR never ran, so no LIST
     * write reached DataReadyCB and the record is the reset word. */
    run("L (iii) own mount failure", false, g, true);
    /* (ii) an EMPTY directory: LIST_DIR still sends the end marker itself,
     * the REAL literal, then a foreign failure arrives as the result. */
    run("L (ii) empty-dir listing + a foreign failure", false,
        after(g, SD_LIST_END_OK), false);
    /* (i) a non-empty listing: entries, then the marker. */
    run("L (i) listing + a foreign failure", false,
        after(after(g, "a.bin 12\r\n"), SD_LIST_END_OK), false);
    /* An aborted listing ends on an entry's LF with no marker: delivered,
     * line closed. Still ran, so still not this listing's failure. */
    run("L aborted listing (line closed) + a foreign failure", false,
        after(g, "a.bin 12\r\n"), false);
    /* A completed listing whose result reads true: as before #1474. */
    run("L completed listing", true, after(g, SD_LIST_END_OK), false);
    printf("%%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""


def build_sources(mgr_text, hdr_text, frame_text, scpi_text):
    mgr = strip_comments(mgr_text)
    hdr = strip_comments(hdr_text)
    frame = strip_comments(frame_text)
    eof = re.search(r'static\s+const\s+char\s+eofMarker\s*\[\s*\]\s*=\s*"[^"]*"\s*;',
                    mgr)
    if not eof:
        raise Refused("no `static const char eofMarker[] = \"...\";`")
    arms, runs = [], []
    for label, anchor, code in ARMS:
        block = enclosing_block(mgr, anchor, label)
        arms.append("static void arm_%s(void) %s" % (label, block))
        # A1/A2 disarm every mode (the arm always cleared `mode`); A3/A4 keep
        # other modes' retry, so for them the mode must survive.
        disarms = label in ("A1", "A2", "A4")
        value = "SD_ASYNC_ERR_MASS_STORAGE" if code.startswith("SD_ASYNC") \
            else "SdAsyncErrorForFsError(openFsError)"
        runs.append('    run_arm("%s", arm_%s, %s, %s);'
                    % (label, label, value, "true" if disarms else "false"))
    main_c = SCAFFOLD % dict(
        mode_enum=enum_block(hdr, "sd_card_manager_mode_t", SDMGR_H),
        target_enum=enum_block(hdr, "sd_card_manager_reply_target_t", SDMGR_H),
        end_enum=enum_block(frame, "sd_get_end_t", FRAME_H),
        state_enum=enum_block(mgr, "sd_card_manager_processState_t", SDMGR),
        mass=define(hdr, "SD_ASYNC_ERR_MASS_STORAGE", SDMGR_H),
        eof=eof.group(0),
        helper=helper_def(mgr),
        arms="\n".join(arms),
        arm_runs="\n".join(runs))
    list_c = LIST_SCAFFOLD % dict(
        end_ok=define(mgr, "SD_LIST_END_OK", SDMGR),
        fragment=list_fragment(strip_comments(scpi_text)))
    return main_c, list_c


def premise_problems(mgr):
    """The L cases compute THIS listing's record from the bytes LIST_DIR
    sends. That rests on three facts about sd_card_manager.c, pinned here so
    a refactor that moves the end marker out of the listing's framing
    generation (e.g. into the handler, after the wait) reports instead of
    silently turning an empty-directory listing into "nothing delivered":
      W1  ListFilesInDirectoryChunked sends the end marker, SD_LIST_END_OK
          for an OK result, for EVERY result but ABORTED -- an empty
          directory included -- through its sendChunk callback;
      W2  sd_listdir_send_chunk hands it to DataReadyCB in LIST mode, the
          only mode DataReadyCB records into the framing word;
      W3  LIST_DIR walks with sd_listdir_send_chunk.
    -> [problem]; [] = all hold. `mgr` is comment-stripped."""
    probs = []
    span = function_span(mgr, "ListFilesInDirectoryChunked")
    body = mgr[span[0]:span[1]] if span else ""
    if not re.search(r"if\s*\(\s*sendChunk\s*&&\s*result\s*!=\s*"
                     r"SD_LISTDIR_ABORTED\s*\)\s*\{[^}]*\(\s*result\s*==\s*"
                     r"SD_LISTDIR_OK\s*\)\s*\?\s*SD_LIST_END_OK[^}]*"
                     r"sendChunk\s*\(\s*\(const uint8_t \*\)\s*marker",
                     body):
        probs.append("W1: the end marker is not sent, SD_LIST_END_OK for OK, "
                     "for every result but ABORTED")
    span = function_span(mgr, "sd_listdir_send_chunk")
    body = mgr[span[0]:span[1]] if span else ""
    if not re.search(r"sd_card_manager_DataReadyCB\s*\(\s*"
                     r"SD_CARD_MANAGER_MODE_LIST_DIRECTORY\s*,", body):
        probs.append("W2: sd_listdir_send_chunk does not deliver in LIST mode")
    try:
        block = enclosing_block(mgr, '"[SD] Listing directory:', "W3")
    except Refused as exc:
        block = ""
        probs.append("W3: %s" % exc)
    if block and not re.search(r"ListFilesInDirectoryChunked\s*\([^;]*"
                               r"sd_listdir_send_chunk\s*\)\s*;", block):
        probs.append("W3: LIST_DIR does not walk with sd_listdir_send_chunk")
    return probs


def compile_run(c_text, workdir, tag):
    src = os.path.join(workdir, tag + ".c")
    exe = os.path.join(workdir, tag)
    with open(src, "w") as fh:
        fh.write(c_text)
    cmd = [os.environ.get("CC", "gcc"), "-std=gnu11", "-O0", "-Wall",
           "-I", SRC,
           "-Werror=implicit-function-declaration", "-Wno-unused-function",
           "-Wno-unused-label", "-o", exe, src]
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    return rp.returncode, rp.stdout


def check(texts, workdir):
    """-> (ok, output). Refused propagates."""
    main_c, list_c = build_sources(*texts)
    rc1, out1 = compile_run(main_c, workdir, "check1474_get")
    rc2, out2 = compile_run(list_c, workdir, "check1474_list")
    probs = premise_problems(strip_comments(texts[0]))
    out3 = "".join("FAIL %s\n" % p for p in probs) or "ok   W1-W3 premises\n"
    return rc1 == 0 and rc2 == 0 and not probs, out1 + out2 + out3


def sources():
    return [read(p) for p in (SDMGR, SDMGR_H, FRAME_H, SCPI_SD)]


# (label, source index, old, new) or (label, source index, [(old, new), ...]):
# each breaks ONE guarded property.
MUTANTS = (
    ("A1 helper call dropped", 0,
     "                        gSDCardData.lastOperationSuccess = false;\n"
     "                        sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);"
     "   /* #1474 */\n"
     "                        gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "                        gSDCardData.currentProcessState",
     "                        gSDCardData.lastOperationSuccess = false;\n"
     "                        gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "                        gSDCardData.currentProcessState"),
    ("A1 helper called after the mode is cleared", 0,
     "                        sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);"
     "   /* #1474 */\n"
     "                        gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "                        gSDCardData.currentProcessState",
     "                        gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "                        sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);\n"
     "                        gSDCardData.currentProcessState"),
    ("A2 helper call dropped", 0,
     "                        sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);"
     "   /* #1474 */\n"
     "                        gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "                        gSDCardData.discMounted = true;",
     "                        gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"
     "                        gSDCardData.discMounted = true;"),
    ("A3 helper call dropped", 0,
     "                    sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);\n"
     "                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n",
     "                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n"),
    ("A3 a terminated GET left armed", 0,
     "                    sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);\n"
     "                    gpSDCardSettings->mode = SD_CARD_MANAGER_MODE_NONE;\n",
     "                    sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);\n"),
    ("A3 every mode disarmed (the retry lost)", 0,
     "                if (gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_READ) {\n"
     "                    sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);\n",
     "                if (1) {\n"
     "                    sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);\n"),
    ("A4 helper call dropped", 0,
     "                    sd_get_fail_before_open(SdAsyncErrorForFsError(openFsError));\n",
     ""),
    ("A4 the FS error not passed through", 0,
     "sd_get_fail_before_open(SdAsyncErrorForFsError(openFsError));",
     "sd_get_fail_before_open(SD_ASYNC_ERR_MASS_STORAGE);"),
    ("H never latches", 0,
     "    sd_card_manager_LatchAsyncError(\n"
     "            scpiError,\n"
     "            replyTarget, replyGeneration);\n"
     "    if (gpSDCardSettings->opGetTagValid) {",
     "    if (gpSDCardSettings->opGetTagValid) {"),
    # Two replacements: take the latch out, put it after the terminator.
    ("H terminates before it latches", 0, [
        ("    sd_card_manager_LatchAsyncError(\n"
         "            scpiError,\n"
         "            replyTarget, replyGeneration);\n"
         "    if (gpSDCardSettings->opGetTagValid) {\n",
         "    if (gpSDCardSettings->opGetTagValid) {\n"),
        ("                (uint8_t*)eofMarker, sizeof(eofMarker) - 1);\n"
         "    }\n"
         "}\n",
         "                (uint8_t*)eofMarker, sizeof(eofMarker) - 1);\n"
         "    }\n"
         "    sd_card_manager_LatchAsyncError(\n"
         "            scpiError,\n"
         "            replyTarget, replyGeneration);\n"
         "}\n")]),
    ("H acts for a mode other than READ", 0,
     "        gpSDCardSettings->mode != SD_CARD_MANAGER_MODE_READ) {\n"
     "        return;",
     "        gpSDCardSettings->mode == SD_CARD_MANAGER_MODE_NONE) {\n"
     "        return;"),
    ("L (ii)/(i) every false result read as this listing's", 3,
     "    if (!sd_card_manager_GetLastOperationResult() &&\n"
     "        (sd_reply_FramingClose(framingGen) & SD_REPLY_FRAMING_DELIVERED) == 0u) {",
     "    if (!sd_card_manager_GetLastOperationResult()) {"),
    ("L (iii) own failure read as delivered (the original bug back)", 3,
     "(sd_reply_FramingClose(framingGen) & SD_REPLY_FRAMING_DELIVERED) == 0u) {",
     "(sd_reply_FramingClose(framingGen) & SD_REPLY_FRAMING_DELIVERED) != 0u) {"),
    ("L the line-open bit read for delivered", 3,
     "(sd_reply_FramingClose(framingGen) & SD_REPLY_FRAMING_DELIVERED) == 0u) {",
     "(sd_reply_FramingClose(framingGen) & SD_REPLY_FRAMING_LINE_OPEN) == 0u) {"),
    ("L another listing's record read", 3,
     "(sd_reply_FramingClose(framingGen) & SD_REPLY_FRAMING_DELIVERED) == 0u) {",
     "(sd_reply_FramingClose(framingGen + 1u) & SD_REPLY_FRAMING_DELIVERED) == 0u) {"),
    ("L check dropped", 3,
     "    if (!sd_card_manager_GetLastOperationResult() &&\n"
     "        (sd_reply_FramingClose(framingGen) & SD_REPLY_FRAMING_DELIVERED) == 0u) {",
     "    if (0) {"),
    ("L the wrong error code", 3,
     "listing did not run: card not mounted or filesystem unusable\\r\\n\");\n"
     "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);",
     "listing did not run: card not mounted or filesystem unusable\\r\\n\");\n"
     "        SCPI_ErrorPush(context, -100);"),
    ("W1 no end marker for an OK (e.g. empty) listing", 0,
     "    if (sendChunk && result != SD_LISTDIR_ABORTED) {",
     "    if (sendChunk && result != SD_LISTDIR_ABORTED && result != SD_LISTDIR_OK) {"),
    ("W2 the listing delivered in another mode", 0,
     "        sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_LIST_DIRECTORY, (uint8_t*)data, len);",
     "        sd_card_manager_DataReadyCB(SD_CARD_MANAGER_MODE_READ, (uint8_t*)data, len);"),
    ("W3 LIST_DIR walks with no send callback", 0,
     "                    sd_listdir_send_chunk);",
     "                    NULL);"),
)


def self_test():
    base = sources()
    work = tempfile.mkdtemp(prefix="check1474_")
    fails = []
    try:
        ok, out = check(base, work)
        print("baseline (the real sources): %s" % ("ok" if ok else "FAIL"))
        if not ok:
            print(out)
            fails.append("baseline")
        for label, idx, *edit in MUTANTS:
            # (old, new), or one list of (old, new) applied in order.
            pairs = edit[0] if len(edit) == 1 else [tuple(edit)]
            texts = list(base)
            bad = [o for o, _ in pairs if texts[idx].count(o) != 1]
            if bad:
                print("FAIL mutant %r: an anchor is not unique or absent"
                      % label)
                fails.append(label)
                continue
            for o, n_ in pairs:
                texts[idx] = texts[idx].replace(o, n_)
            try:
                mok, mout = check(texts, work)
            except Refused as exc:
                mok, mout = False, "refused: %s" % exc
            reported = not mok
            # Say WHAT caught it: a failing case is evidence for the property
            # named; a refused extraction only says the source changed shape.
            why = next((ln for ln in mout.splitlines()
                        if ln.startswith(("FAIL", "refused"))), "")
            print("%s mutant reported: %s  [%s]" % (
                "ok  " if reported else "FAIL", label, why.strip()))
            if not reported:
                fails.append(label)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("self-test: %d failure(s)" % len(fails))
    return 1 if fails else 0


def main(argv):
    if "--self-test" in argv[1:]:
        return self_test()
    work = tempfile.mkdtemp(prefix="check1474_")
    try:
        ok, out = check(sources(), work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    sys.stdout.write(out)
    print("check_1474: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
