#!/usr/bin/env python3
"""#1422: a remount after a failed write waits for the card instead of ending
SD logging after about one second.

One SD block read that stalled for 600 ms used to end SD logging for good. The
session's resume remounted the card, and MOUNT_DISK gave up after 10 attempts
100 ms apart. A card the driver had dropped could not be back by then: it
returns only on a detect poll (1000 ms) plus a full media init. The retries
also slept inside sd_card_manager_ProcessState, which shares its task with
DRV_SDSPI_Tasks and SYS_FS_Tasks, so the driver got one pass per attempt.

sd_card_manager.c is not host-compilable, so this check does two things.

BEHAVIOUR. It extracts the REAL sd_RemountStep() and its result enum from
sd_card_manager.c, compiles them against the REAL sd_card_manager_mode_t
(sd_card_manager.h) and SYS_FS_ERROR (sys_fs.h), and runs every combination of
resume flag x mode x error x failure count x time waited. Expectations come
from an oracle in this file that reads the two bounds out of the source, not
from the function. Each behaviour mutant must make the run fail.

WIRING (W1-W5). Behaviour of a helper nobody calls proves nothing, so it pins,
in comment-stripped source:
  W1  MOUNT_DISK passes resumingAfterError, the mode and the mount's own
      SYS_FS_Error() to sd_RemountStep;
  W2  the WAIT branch forces a detect poll and does not vTaskDelay;
  W3  MOUNT_DISK returns early while a wait is between attempts;
  W4  INIT clears remountWaiting, so a new session never inherits a wait;
  W5  a successful mount clears remountWaiting.

WHAT A CORRECT CHANGE WILL BREAK: the wiring half reads source text, so
renaming these symbols or moving the logic fails it with the behaviour intact.
Update the pin in the same PR; do not delete it.

usage: check_1422_remount_step.py [--out BIN]
"""
import argparse
import itertools
import os
import re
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
SYSFS_H = os.path.join(SRC, "config", "default", "system", "fs", "sys_fs.h")

STEP = "sd_RemountStep"


class Refused(Exception):
    pass


def read(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        return fh.read().replace("\r\n", "\n")


def extract_def(code, name):
    """`<signature> { body }` of the ONE definition of `name`, by balanced
    braces over comment-stripped text."""
    defs = list(re.finditer(r"^[A-Za-z_][\w \t\*]*\b%s\s*\([^;{]*\)\s*\{"
                            % re.escape(name), code, re.M))
    if len(defs) != 1:
        raise Refused("%d definitions of %s, need 1" % (len(defs), name))
    span = function_span(code[defs[0].start():], name)
    return code[defs[0].start():defs[0].start() + span[1] + 1]


def enum_block(code, typename):
    m = re.search(r"typedef\s+enum\s*\{[^}]*\}\s*%s\s*;" % re.escape(typename),
                  code)
    if not m:
        raise Refused("no typedef enum %s" % typename)
    return m.group(0)


def define_int(code, name):
    m = re.search(r"^\s*#define\s+%s\s+\(?(\d+)U?\)?" % re.escape(name), code, re.M)
    if not m:
        raise Refused("no #define %s" % name)
    return int(m.group(1))


def oracle(resuming, mode, err, failures, waited, max_retries, wait_ms):
    """The rule #1422 states, written independently of the C."""
    if resuming and mode == "SD_CARD_MANAGER_MODE_WRITE" \
            and err == "SYS_FS_ERROR_NOT_READY":
        return "SD_REMOUNT_GIVE_UP" if (waited >= wait_ms or failures == 255) \
            else "SD_REMOUNT_WAIT"
    return "SD_REMOUNT_GIVE_UP" if failures >= max_retries else "SD_REMOUNT_RETRY"


SCAFFOLD = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define SD_MOUNT_MAX_RETRIES /*@@MAX@@*/
#define SD_REMOUNT_AFTER_ERROR_WAIT_MS /*@@WAIT@@*/U
/*@@MODE_ENUM@@*/
/*@@FS_ENUM@@*/
/*@@STEP_ENUM@@*/
/*@@FUNC@@*/

static int fails, checks;
static void expect(int got, int want, const char *name) {
    ++checks;
    if (got != want) { ++fails; printf("[FAIL] %s: got %d want %d\n", name, got, want); }
}

int main(void) {
    /*@@CASES@@*/
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
"""

MODES = ("SD_CARD_MANAGER_MODE_NONE", "SD_CARD_MANAGER_MODE_READ",
         "SD_CARD_MANAGER_MODE_WRITE")
ERRS = ("SYS_FS_ERROR_NOT_READY", "SYS_FS_ERROR_NO_FILESYSTEM",
        "SYS_FS_ERROR_DISK_ERR")


def cases(max_retries, wait_ms):
    failures = sorted({1, max_retries - 1, max_retries, max_retries + 1, 254, 255})
    waited = sorted({0, wait_ms - 1, wait_ms, wait_ms + 1, 10 * wait_ms})
    out = []
    for res, mode, err, f, w in itertools.product((0, 1), MODES, ERRS,
                                                  failures, waited):
        want = oracle(res, mode, err, f, w, max_retries, wait_ms)
        name = "r%d_%s_%s_f%d_w%d" % (res, mode[21:], err[13:], f, w)
        out.append('expect(%s(%s, %s, %s, %d, %du), %s, "%s");'
                   % (STEP, "true" if res else "false", mode, err, f, w,
                      want, name))
    return "\n    ".join(out)


# (name, old, new, a case it must fail)
MUTANTS = (
    ("no_resume_gate", "resumingAfterError\n            && ", "",
     "r0_WRITE_NOT_READY_f10_w0"),
    ("any_mode_waits", "(mode == SD_CARD_MANAGER_MODE_WRITE)", "true",
     "r1_READ_NOT_READY_f10_w0"),
    ("any_error_waits", "(err == SYS_FS_ERROR_NOT_READY)", "true",
     "r1_WRITE_NO_FILESYSTEM_f10_w0"),
    ("bound_off_by_one", "waitedMs >= SD_REMOUNT_AFTER_ERROR_WAIT_MS",
     "waitedMs > SD_REMOUNT_AFTER_ERROR_WAIT_MS", "r1_WRITE_NOT_READY_f1_w3000"),
    ("no_counter_cap", "\n                || (failures == UINT8_MAX)", "",
     "r1_WRITE_NOT_READY_f255_w0"),
    ("wait_never_ends", "? SD_REMOUNT_GIVE_UP : SD_REMOUNT_WAIT",
     "? SD_REMOUNT_WAIT : SD_REMOUNT_WAIT", "r1_WRITE_NOT_READY_f1_w3000"),
    ("old_rule_off_by_one", "failures >= SD_MOUNT_MAX_RETRIES",
     "failures > SD_MOUNT_MAX_RETRIES", "r0_WRITE_NOT_READY_f10_w0"),
)


def compile_run(parts, case_text, workdir, tag, werror):
    text = SCAFFOLD
    for key, val in parts.items():
        text = text.replace(key, val)
    text = text.replace("/*@@CASES@@*/", case_text)
    src = os.path.join(workdir, "t1422_%s.c" % tag)
    exe = os.path.join(workdir, "t1422_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cmd = [os.environ.get("CC", "gcc"), "-std=gnu11", "-O0", "-Wall", "-Wextra",
           "-o", exe, src]
    if werror:
        cmd.insert(1, "-Werror")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    return rp.returncode, rp.stdout


def case_body(code, label):
    """The text of one `case <label>:` arm of the state switch, up to the next
    top-level `case SD_CARD_MANAGER_PROCESS_STATE_`."""
    m = re.search(r"case\s+%s\s*:" % re.escape(label), code)
    if not m:
        raise Refused("no case %s" % label)
    nxt = re.search(r"\n\s*case\s+SD_CARD_MANAGER_PROCESS_STATE_\w+\s*:",
                    code[m.end():])
    return code[m.end():m.end() + (nxt.start() if nxt else len(code))]


def wiring(code):
    problems = []
    mount = case_body(code, "SD_CARD_MANAGER_PROCESS_STATE_MOUNT_DISK")
    init = case_body(code, "SD_CARD_MANAGER_PROCESS_STATE_INIT")
    flat = re.sub(r"\s+", " ", mount)
    # W1
    if not re.search(r"SYS_FS_ERROR mountErr = SYS_FS_Error\(\)", flat) or \
       not re.search(r"%s\( gSDCardData\.resumingAfterError, gpSDCardSettings->mode, "
                     r"mountErr, gSDCardData\.mountRetryCount, waitedMs\)" % STEP, flat):
        problems.append("W1: MOUNT_DISK does not pass resumingAfterError, mode "
                        "and SYS_FS_Error() to %s" % STEP)
    # W2
    w = re.search(r"if \(step == SD_REMOUNT_WAIT\) \{(.*?)\} else if \(step == "
                  r"SD_REMOUNT_GIVE_UP\)", flat)
    if not w:
        problems.append("W2: no WAIT branch ahead of the GIVE_UP branch")
    else:
        if "DRV_SDSPI_DetectPollExpireNow(0)" not in w.group(1):
            problems.append("W2: the WAIT branch does not force a detect poll")
        if "vTaskDelay" in w.group(1):
            problems.append("W2: the WAIT branch blocks the SD task")
    # W3
    if not re.match(r"\s*\{?\s*if \(gSDCardData\.remountWaiting && "
                    r"\(xTaskGetTickCount\(\) - gSDCardData\.remountLastTry\) < "
                    r"pdMS_TO_TICKS\(SD_MOUNT_RETRY_DELAY_MS\)\) \{ break; \}", flat):
        problems.append("W3: MOUNT_DISK does not start with the between-attempts "
                        "early return")
    # W4
    if "gSDCardData.remountWaiting = false;" not in init:
        problems.append("W4: INIT does not clear remountWaiting")
    # W5
    if not re.search(r"\} else \{ gSDCardData\.remountWaiting = false; FATFS \*fs",
                     flat):
        problems.append("W5: a successful mount does not clear remountWaiting")
    return problems


def run(out):
    code = strip_comments(read(SDMGR))
    parts = {
        "/*@@MAX@@*/": str(define_int(code, "SD_MOUNT_MAX_RETRIES")),
        "/*@@WAIT@@*/": str(define_int(code, "SD_REMOUNT_AFTER_ERROR_WAIT_MS")),
        "/*@@MODE_ENUM@@*/": enum_block(strip_comments(read(SDMGR_H)),
                                        "sd_card_manager_mode_t"),
        "/*@@FS_ENUM@@*/": enum_block(strip_comments(read(SYSFS_H)), "SYS_FS_ERROR"),
        "/*@@STEP_ENUM@@*/": enum_block(code, "sd_remount_step_t"),
        "/*@@FUNC@@*/": extract_def(code, STEP),
    }
    max_retries = int(parts["/*@@MAX@@*/"])
    wait_ms = int(parts["/*@@WAIT@@*/"])
    case_text = cases(max_retries, wait_ms)
    failed = []
    with tempfile.TemporaryDirectory() as wd:
        rc, so = compile_run(parts, case_text, wd, "base", True)
        print(so.strip().splitlines()[-1] if so.strip() else "(no output)")
        if rc != 0:
            print(so)
            failed.append("behaviour: the real %s fails its cases" % STEP)
        for name, old, new, must in MUTANTS:
            body = parts["/*@@FUNC@@*/"]
            if body.count(old) != 1:
                failed.append("mutant %s: anchor found %d times" % (name, body.count(old)))
                continue
            mp = dict(parts)
            mp["/*@@FUNC@@*/"] = body.replace(old, new)
            rc, so = compile_run(mp, case_text, wd, name, False)
            if rc == 0 or ("[FAIL] %s:" % must) not in so:
                failed.append("mutant %s survived (or missed %s)" % (name, must))
            else:
                print("mutant %s killed" % name)
    for p in wiring(code):
        failed.append(p)
    if out:
        with open(out, "w", encoding="utf-8") as fh:
            fh.write("#!/bin/sh\n# generated by check_1422_remount_step.py\n"
                     "exit %d\n" % (1 if failed else 0))
        os.chmod(out, 0o755)
    for f in failed:
        print("[FAIL] " + f)
    print("check_1422_remount_step: %s" % ("FAIL" if failed else "PASS"))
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
