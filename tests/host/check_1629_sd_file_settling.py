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
Each behaviour mutant must fail a named case.

WIRING (comment-stripped source):
  W1  SCPI_StorageSDLoggingSet gates on sd_card_manager_NameStageBusy() and no
      longer calls sd_card_manager_IsBusy();
  W2  sd_card_manager_NameStageBusy() reads the claim (gSdScpiClaim), the NULL
      settings guard, the mode, the process state and BOTH handles (file and
      manifest), inside one critical section, and calls sd_NameStageBusy;
  W3  sd_card_manager.h declares bool sd_card_manager_NameStageBusy(void).
--self-test also runs the wiring check on mutated sources, one per W item.

What this does NOT prove: that nothing reads the staged name during the
settle. That is argued in sd_NameStageBusy's comment (the manager reads
`file` only on the WRITE path, and a closing session keeps its file open
until UNMOUNT has finished with it). The board leg is daqifi-python-test-suite.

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
            "gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID", PURE + "(")
    if enter < 0 or leave < enter:
        bad.append("W2: %s has no critical section" % WRAP)
    else:
        inside = w[enter:leave]
        for n in need:
            if n not in inside:
                bad.append("W2: %s does not read %s inside its critical section"
                           % (WRAP, n))
    if not re.search(r"\bbool\s+%s\s*\(\s*void\s*\)\s*;" % WRAP, strip_comments(hdr)):
        bad.append("W3: sd_card_manager.h does not declare %s(void)" % WRAP)
    return bad


WIRING_MUTANTS = (
    ("handler_uses_isbusy", "scpi", "if (sd_card_manager_NameStageBusy())",
     "if (sd_card_manager_IsBusy())", "W1"),
    ("manifest_not_read", "mgr",
     " ||\n                            gSDCardData.manifestHandle != SYS_FS_HANDLE_INVALID", "", "W2"),
    ("claim_not_read", "mgr", "busy = gSdScpiClaim || ", "busy = ", "W2"),
    ("not_declared", "hdr", "    bool sd_card_manager_NameStageBusy(void);\n", "", "W3"),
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
