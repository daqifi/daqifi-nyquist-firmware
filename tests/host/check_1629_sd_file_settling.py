#!/usr/bin/env python3
"""#1629: SD:FILE sent straight after SD:ENAble 1 must be accepted.

SD:ENAble passes the SD manager through DEINIT and UNMOUNT_DISK on its way back
to INIT, and sd_card_manager_IsBusy() counts both as busy. SD:FILE gated on
IsBusy(), so a name sent in the same write as the enable was refused with -200
and the recording went to the name staged before (default.bin on a fresh
board). The fix gives SD:FILE its own test, sd_card_manager_NameStageBusy().

sd_card_manager.c is not host-compilable, so this check does two things.

BEHAVIOUR. It extracts the REAL sd_NameStageBusy() and compiles it against the
REAL enums (sd_card_manager_mode_t from the header, sd_card_manager_processState_t
from the .c), then runs:
  - the SD:ENAble settle sequence (DEINIT, UNMOUNT_DISK, INIT, IDLE with no mode
    and nothing open): SD:FILE accepted at every step. On main before the fix
    the gate was IsBusy(), which refuses DEINIT and UNMOUNT_DISK, so this is
    the case that fails without the fix (see the "gate_is_isbusy" mutant);
  - a recording that is still closing (mode NONE, UNMOUNT_DISK, its file or
    manifest open): refused;
  - every mode other than NONE, in every state: refused;
  - every state outside the four settle/idle ones, with no mode set: refused.
Each behaviour mutant must fail a named case. (`sessionFileOpen` also carries
"an OPEN_FILE pass is running", so the closing-session cases cover it.)

WIRING (comment-stripped source):
  W1  SCPI_StorageSDLoggingSet gates on sd_card_manager_NameStageBusy() and no
      longer calls sd_card_manager_IsBusy();
  W2  sd_card_manager_NameStageBusy() reads the claim (gSdScpiClaim), the NULL
      settings guard, the mode, the process state and BOTH handles (file and
      manifest) and the OPEN_FILE-pass flag (gSdOpenFilePass), inside one
      critical section, and passes the mode, the state and the
      handles-or-flag expression AS THE ARGUMENTS of sd_NameStageBusy (read
      but not passed would pin nothing);
  W3  sd_card_manager.h declares bool sd_card_manager_NameStageBusy(void);
  W4  (#1629 review) sd_card_manager_ProcessState() clears gSdOpenFilePass
      as its last statement and has no return that could skip it, and the
      OPEN_FILE case sets it (inside a critical section) before its first
      statement that builds a path;
  W5  (#1629 review) the handler re-takes sd_card_manager_NameStageBusy()
      inside the critical section that commits the name, and gates the commit
      on it; the same for the bare form's commit of the overwrite flag;
  W6  (#1629 final gate) SCPI_StorageSDDirectorySet gates on the SAME
      predicate, inside the critical section that writes the directory, and no
      longer calls IsBusy(). With SD:DIR on IsBusy() a batched `SD:ENAble 1`,
      `SD:DIR "b"`, `SD:FILE "x",1` refused the directory and accepted the
      name, so the overwrite grant landed on the OLD directory's file;
  W7  (#1629 final gate r2) the LIST_DIR case hands ListFilesInDirectoryChunked
      a LOCAL copy of sd_ListDirTarget(), taken inside a critical section
      before the call. SD:DIRectory is now accepted after a teardown from the
      other transport writes DEINIT, which can land while the listing is
      inside SYS_FS_DirOpen; a pointer into the live settings would then build
      the walk root from the new name after opening the old one.
--self-test also runs the wiring check on mutated sources, one per W item.

Why W4: a teardown (STR:STOP, START's own timeout, an auto-stop, SD:ENAble
mid-session) writes DEINIT from the SCPI task, which preempts the SD task. If
that lands while an OPEN_FILE pass is still building its name -- a session's
first open, or a rotation, so no file is open yet -- DEINIT with no mode and
nothing open looks exactly like the SD:ENAble settle. Without the flag SD:FILE
was accepted there and the preempted pass opened the NEW name.

What this does NOT prove: that nothing else reads the staged name during the
settle. That is argued in sd_NameStageBusy's comment: the SD task reads
`file`, `fileIsDefault` and `overwriteExisting` in OPEN_FILE and through a
session's open file, and both are refused. The board leg is
daqifi-python-test-suite.

Usage: check_1629_sd_file_settling.py | --self-test
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import strip_comments, function_span  # noqa: E402
from check_1362_standby_deinit import (Refused, read, extract_def,      # noqa: E402
                                       enum_block, enum_names)

SRC = os.path.join(HERE, os.pardir, os.pardir, "firmware", "src")
SDMGR = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.c")
SDMGR_H = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.h")
SCPI_SD = os.path.join(SRC, "services", "SCPI", "SCPIStorageSD.c")

PURE = "sd_NameStageBusy"
WRAP = "sd_card_manager_NameStageBusy"
HANDLER = "SCPI_StorageSDLoggingSet"
DIR_HANDLER = "SCPI_StorageSDDirectorySet"
SETTLE = ("SD_CARD_MANAGER_PROCESS_STATE_IDLE", "SD_CARD_MANAGER_PROCESS_STATE_INIT",
          "SD_CARD_MANAGER_PROCESS_STATE_DEINIT",
          "SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK")
NONE = "SD_CARD_MANAGER_MODE_NONE"

SCAFFOLD = r"""
#include <stdbool.h>
#include <stdio.h>
/*@@ENUMS@@*/
/*@@FUNC@@*/
static int fails, checks;
static void expect(bool got, bool want, const char *name) {
    ++checks;
    if (got != want) { ++fails; printf("[FAIL] %s: got %d want %d\n", name, got, want); }
}
int main(void) {
    /*@@CASES@@*/
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
"""


def cases(modes, states):
    out = []
    # The SD:ENAble 1 settle, in the order the manager steps it.
    for st in ("DEINIT", "UNMOUNT_DISK", "INIT", "IDLE"):
        out.append('expect(%s(%s, SD_CARD_MANAGER_PROCESS_STATE_%s, false), false, '
                   '"enable_settle_%s_accepted");' % (PURE, NONE, st, st))
    out.append('expect(%s(%s, SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK, true), true, '
               '"closing_recording_refused");' % (PURE, NONE))
    out.append('expect(%s(%s, SD_CARD_MANAGER_PROCESS_STATE_DEINIT, true), true, '
               '"closing_recording_deinit_refused");' % (PURE, NONE))
    for m in modes:
        for s in states:
            for op in (0, 1):
                want = m != NONE or op or s not in SETTLE
                out.append('expect(%s(%s, %s, %s), %s, "grid_%s_%s_open%d");'
                           % (PURE, m, s, "true" if op else "false",
                              "true" if want else "false", m, s, op))
    return "\n    ".join(out)


# (name, old, new, the case it must fail)
MUTANTS = (
    ("gate_is_isbusy", "        case SD_CARD_MANAGER_PROCESS_STATE_DEINIT:\n"
     "        case SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK:\n", "",
     "enable_settle_DEINIT_accepted"),
    ("unmount_refused", "        case SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK:\n", "",
     "enable_settle_UNMOUNT_DISK_accepted"),
    ("open_file_ignored", " || sessionFileOpen", "", "closing_recording_refused"),
    ("mode_ignored", "mode != SD_CARD_MANAGER_MODE_NONE || ", "",
     "grid_SD_CARD_MANAGER_MODE_WRITE_SD_CARD_MANAGER_PROCESS_STATE_IDLE_open0"),
    ("list_accepted", "        case SD_CARD_MANAGER_PROCESS_STATE_IDLE:\n",
     "        case SD_CARD_MANAGER_PROCESS_STATE_IDLE:\n"
     "        case SD_CARD_MANAGER_PROCESS_STATE_LIST_DIR:\n",
     "grid_SD_CARD_MANAGER_MODE_NONE_SD_CARD_MANAGER_PROCESS_STATE_LIST_DIR_open0"),
)


def compile_run(func, enums, case_text, wd, tag):
    text = (SCAFFOLD.replace("/*@@ENUMS@@*/", enums)
            .replace("/*@@FUNC@@*/", func).replace("/*@@CASES@@*/", case_text))
    src = os.path.join(wd, "t1629_%s.c" % tag)
    exe = os.path.join(wd, "t1629_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cmd = [os.environ.get("CC", "gcc"), "-std=gnu11", "-O0", "-Wall", "-Wextra",
           "-o", exe, src]
    if tag == "base":
        cmd.insert(1, "-Werror")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    return rp.returncode, rp.stdout


def body_of(code, name, path):
    m = re.search(r"\b%s\s*\([^;{]*\)\s*\{" % re.escape(name), code)
    if not m:
        raise Refused("no definition of %s in %s" % (name, path))
    span = function_span(code[m.start():], name)
    return code[m.start():m.start() + span[1] + 1]


def call_args(code, name):
    """The text between the parentheses of the first call to `name`."""
    i = code.find(name + "(")
    if i < 0:
        return ""
    i += len(name) + 1
    depth = 1
    for j in range(i, len(code)):
        if code[j] == "(":
            depth += 1
        elif code[j] == ")":
            depth -= 1
            if depth == 0:
                return code[i:j]
    return ""


def committed_under_recheck(body, write, gate):
    """Is EVERY occurrence of `write` preceded, in its own critical section, by
    a re-take of the predicate and an `if (... !<gate> ...)` that guards it?
    (Every one: the named and the bare SD:FILE forms write the same field.)"""
    starts = [m.start() for m in re.finditer(re.escape(write), body)]
    if not starts:
        return False
    for at in starts:
        e = body.rfind("taskENTER_CRITICAL()", 0, at)
        seg = body[e:at] if e >= 0 else ""
        if not (WRAP + "()" in seg and re.search(r"if\s*\([^)]*!\s*%s" % gate, seg)):
            return False
    return True


def wiring(scpi, mgr, hdr):
    """Problems with W1-W3, as a list of strings (empty = pinned)."""
    bad = []
    h = body_of(strip_comments(scpi), HANDLER, SCPI_SD)
    if not re.search(r"if\s*\(\s*%s\s*\(\s*\)\s*\)" % WRAP, h):
        bad.append("W1: %s does not gate on %s()" % (HANDLER, WRAP))
    if "sd_card_manager_IsBusy(" in h:
        bad.append("W1: %s still calls sd_card_manager_IsBusy()" % HANDLER)
    try:
        w = body_of(strip_comments(mgr), WRAP, SDMGR)
    except Refused:
        bad.append("W2: no definition of %s" % WRAP)
        w = ""
    enter, leave = w.find("taskENTER_CRITICAL()"), w.find("taskEXIT_CRITICAL()")
    need = ("gSdScpiClaim", "gpSDCardSettings == NULL", "gpSDCardSettings->mode",
            "gSDCardData.currentProcessState",
            "gSDCardData.fileHandle != SYS_FS_HANDLE_INVALID",
            "gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID",
            "gSdOpenFilePass", PURE + "(")
    if enter < 0 or leave < enter:
        bad.append("W2: %s has no critical section" % WRAP)
    else:
        inside = w[enter:leave]
        for n in need:
            if n not in inside:
                bad.append("W2: %s does not read %s inside its critical section"
                           % (WRAP, n))
        args = call_args(inside, PURE)
        for n in need[2:-1]:
            if n not in args:
                bad.append("W2: %s does not pass %s as an argument of %s"
                           % (WRAP, n, PURE))
    if not re.search(r"\bbool\s+%s\s*\(\s*void\s*\)\s*;" % WRAP, strip_comments(hdr)):
        bad.append("W3: sd_card_manager.h does not declare %s(void)" % WRAP)
    try:
        ps = body_of(strip_comments(mgr), "sd_card_manager_ProcessState", SDMGR)
    except Refused:
        ps = ""
    sw = ps.find("switch (gSDCardData.currentProcessState)")
    last = ps.rstrip()[:-1].rstrip()   # the body without its closing brace
    if sw < 0 or not last.endswith("gSdOpenFilePass = false;"):
        bad.append("W4: ProcessState does not clear gSdOpenFilePass as its last "
                   "statement (a park after an OPEN_FILE exit would keep it set)")
    if re.search(r"\breturn\b", ps):
        bad.append("W4: ProcessState has a return, which can skip the clear")
    case = ps.find("case SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE:")
    first = ps.find("memset(gSDCardData.filePath", case) if case >= 0 else -1
    seg = ps[case:first] if 0 <= case < first else ""
    e2, x2 = seg.find("taskENTER_CRITICAL()"), seg.find("taskEXIT_CRITICAL()")
    if not (0 <= e2 < x2 and "gSdOpenFilePass =" in seg[e2:x2]):
        bad.append("W4: the OPEN_FILE case does not set gSdOpenFilePass in a "
                   "critical section before it builds a path")
    if not committed_under_recheck(h, "memcpy(pSDCardRuntimeConfig->file", "nameBusy"):
        bad.append("W5: the name commit does not re-check %s() in its own "
                   "critical section" % WRAP)
    if not committed_under_recheck(
            h, "pSDCardRuntimeConfig->overwriteExisting = overwriteAsked;", "nameBusy"):
        bad.append("W5: the bare form's overwrite commit does not re-check %s() "
                   "in its own critical section" % WRAP)
    lc = ps.find("case SD_CARD_MANAGER_PROCESS_STATE_LIST_DIR:")
    call = ps.find("ListFilesInDirectoryChunked(", lc) if lc >= 0 else -1
    seg7 = ps[lc:call] if 0 <= lc < call else ""
    e7, x7 = seg7.find("taskENTER_CRITICAL()"), seg7.find("taskEXIT_CRITICAL()")
    args7 = call_args(ps[call:], "ListFilesInDirectoryChunked") if call >= 0 else ""
    if not (re.search(r"\bchar\s+listTarget\s*\[", seg7)
            and 0 <= e7 < x7
            and re.search(r"strncpy\s*\(\s*listTarget\s*,\s*sd_ListDirTarget\s*\(",
                          seg7[e7:x7])
            and args7.split(",")[0].strip() == "listTarget"):
        bad.append("W7: the LIST_DIR case does not list a local copy of "
                   "sd_ListDirTarget() taken in a critical section")
    d = body_of(strip_comments(scpi), DIR_HANDLER, SCPI_SD)
    if "sd_card_manager_IsBusy(" in d:
        bad.append("W6: %s still calls sd_card_manager_IsBusy()" % DIR_HANDLER)
    if not committed_under_recheck(d, "memcpy(pSDCardRuntimeConfig->directory", "busy"):
        bad.append("W6: %s does not gate the directory write on %s() in the "
                   "same critical section" % (DIR_HANDLER, WRAP))
    return bad


WIRING_MUTANTS = (
    ("handler_uses_isbusy", "scpi", "if (sd_card_manager_NameStageBusy())",
     "if (sd_card_manager_IsBusy())", "W1"),
    ("manifest_not_read", "mgr",
     " ||\n                            gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID", "", "W2"),
    ("claim_not_read", "mgr", "busy = gSdScpiClaim || ", "busy = ", "W2"),
    ("not_declared", "hdr", "    bool sd_card_manager_NameStageBusy(void);\n", "", "W3"),
    ("pass_flag_not_read", "mgr",
     " ||\n                            gSdOpenFilePass);", ");", "W2"),
    ("pass_flag_never_cleared", "mgr",
     "    gSdOpenFilePass = false;\n}\n", "}\n", "W4"),
    ("pass_clear_not_last", "mgr",
     "    gSdOpenFilePass = false;\n}\n", "    gSdOpenFilePass = false;\n    gSdRotating = gSdRotating;\n}\n", "W4"),
    ("pass_returns_early", "mgr",
     "        default:\n            break;\n    }\n    /* #1629 review: the pass",
     "        default:\n            return;\n    }\n    /* #1629 review: the pass", "W4"),
    ("pass_flag_never_set", "mgr",
     "            gSdOpenFilePass = (gSDCardData.currentProcessState ==\n"
     "                               SD_CARD_MANAGER_PROCESS_STATE_OPEN_FILE);\n", "", "W4"),
    ("commit_not_rechecked", "scpi",
     "        nameBusy = sd_card_manager_NameStageBusy();\n        /* #1124 r21",
     "        nameBusy = false;\n        /* #1124 r21", "W5"),
    ("bare_commit_not_rechecked", "scpi",
     "        nameBusy = sd_card_manager_NameStageBusy();\n        if (!nameBusy) {\n"
     "            pSDCardRuntimeConfig->overwriteExisting = overwriteAsked;",
     "        nameBusy = false;\n        if (!nameBusy) {\n"
     "            pSDCardRuntimeConfig->overwriteExisting = overwriteAsked;", "W5"),
    ("args_not_passed", "mgr",
     "                            gSDCardData.currentProcessState,\n"
     "                            gSDCardData.fileHandle",
     "                            gSDCardData.currentProcessState,\n"
     "                            false) && (gSDCardData.fileHandle", "W2"),
    ("dir_uses_isbusy", "scpi",
     "    busy = sd_card_manager_NameStageBusy();\n    if (!busy) {\n"
     "        memcpy(pSDCardRuntimeConfig->directory",
     "    busy = sd_card_manager_IsBusy();\n    if (!busy) {\n"
     "        memcpy(pSDCardRuntimeConfig->directory", "W6"),
    ("list_uses_live_pointer", "mgr",
     "            char listTarget[SD_CARD_MANAGER_CONF_DIR_NAME_LEN_MAX + 1];\n"
     "            taskENTER_CRITICAL();\n"
     "            (void)strncpy(listTarget, sd_ListDirTarget(gpSDCardSettings),\n"
     "                          sizeof(listTarget) - 1u);\n"
     "            listTarget[sizeof(listTarget) - 1u] = '\\0';\n"
     "            taskEXIT_CRITICAL();\n",
     "            const char* listTarget = sd_ListDirTarget(gpSDCardSettings);\n",
     "W7"),
    ("list_copy_unlocked", "mgr",
     "            taskENTER_CRITICAL();\n"
     "            (void)strncpy(listTarget, sd_ListDirTarget(gpSDCardSettings),",
     "            (void)strncpy(listTarget, sd_ListDirTarget(gpSDCardSettings),",
     "W7"),
    ("dir_not_gated", "scpi",
     "    busy = sd_card_manager_NameStageBusy();\n    if (!busy) {\n"
     "        memcpy(pSDCardRuntimeConfig->directory",
     "    busy = false;\n    if (!busy) {\n"
     "        memcpy(pSDCardRuntimeConfig->directory", "W6"),
)


def main(argv):
    self_test = "--self-test" in argv[1:]
    mgr, hdr, scpi = read(SDMGR), read(SDMGR_H), read(SCPI_SD)
    bad = wiring(scpi, mgr, hdr)
    if bad:
        print("\n".join("[FAIL] " + b for b in bad))
        return 1
    mode_enum = enum_block(hdr, "sd_card_manager_mode_t", SDMGR_H)
    state_enum = enum_block(mgr, "sd_card_manager_processState_t", SDMGR)
    modes, states = enum_names(mode_enum), enum_names(state_enum)
    for s in SETTLE:
        if s not in states:
            raise Refused("state %s not in the enum" % s)
    func = extract_def(mgr, PURE, SDMGR)
    enums = mode_enum + "\n" + state_enum
    case_text = cases(modes, states)
    with tempfile.TemporaryDirectory() as wd:
        rc, out = compile_run(func, enums, case_text, wd, "base")
        if rc != 0:
            print(out)
            return 1
        print("ok: %s" % out.strip().splitlines()[-1])
        if not self_test:
            print("ok: SD:FILE is accepted through the SD:ENAble settle and refused "
                  "while a session is open or the card is busy")
            return 0
        survived = []
        for name, old, new, case in MUTANTS:
            if func.count(old) != 1:
                raise Refused("mutant %s: text found %d times, need 1"
                              % (name, func.count(old)))
            rc, out = compile_run(func.replace(old, new), enums, case_text, wd, "m")
            killed = rc != 0 and ("[FAIL] %s:" % case) in out
            print("  mutant %-20s -> %s" % (name, "killed (%s)" % case
                                             if killed else "SURVIVED"))
            if not killed:
                survived.append(name)
    srcs = {"scpi": scpi, "mgr": mgr, "hdr": hdr}
    for name, which, old, new, tag in WIRING_MUTANTS:
        if srcs[which].count(old) != 1:
            raise Refused("wiring mutant %s: text found %d times, need 1"
                          % (name, srcs[which].count(old)))
        ms = dict(srcs)
        ms[which] = srcs[which].replace(old, new)
        got = wiring(ms["scpi"], ms["mgr"], ms["hdr"])
        killed = any(g.startswith(tag + ":") for g in got)
        print("  mutant %-20s -> %s" % (name, "killed (%s)" % tag
                                         if killed else "SURVIVED"))
        if not killed:
            survived.append(name)
    if survived:
        print("SURVIVING MUTANTS: %s" % survived)
        return 1
    print("self-test: %d mutants, 0 survived" % (len(MUTANTS) + len(WIRING_MUTANTS)))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
