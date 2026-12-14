#!/usr/bin/env python3
"""#1362: a mode-NONE sd_UpdateSettingsImpl() call while the manager is idle
and the device is not powered must not force DEINIT.

Before the fix, SD:ENAble in STANDBY stored DEINIT, which app_SDCardTask never
stepped (it parks in WAIT_POWER_UP), and DEINIT reads as busy, so the next
SD:ENAble 0 was refused with -200 until power-up.

Neither sd_card_manager.c nor app_freertos.c is host-compilable, so this check
does two things.

BEHAVIOUR. It extracts the REAL sd_ArmNeedsDeinit() from sd_card_manager.c and
the REAL app_SDCard_PowerAllowsSd() from app_freertos.c (balanced braces;
hash_function.extract for the first), compiles both against the REAL enums (sd_card_manager_mode_t
from sd_card_manager.h, POWER_STATE from PowerStates.h, parsed out of those
headers), and runs every case: each mode x idle x powered for the decision, and
each power state plus a NULL power record for the predicate. Each behaviour
mutant must then fail a named case.

WIRING (comment-stripped source):
  W1  sd_UpdateSettingsImpl() calls
      sd_ArmNeedsDeinit(gpSDCardSettings->mode, sd_card_manager_IsIdle(),
      app_SDCard_PowerAllowsSd()) exactly once, into a local that, when false,
      takes an early `return true;`, all under gpSDCardSettings != NULL;
  W2  that call comes AFTER the settings are copied in (memcpy into
      gpSDCardSettings) and BEFORE both the sticky teardown flag
      (gSdTeardownRequested = true) and the DEINIT store;
  W3  app_SDCardTask's WAIT_POWER_UP case leaves on app_SDCard_PowerAllowsSd()
      and does not open-code the power test, so the gate and the task cannot
      disagree on what "powered" means;
  W4  app_freertos.h declares app_SDCard_PowerAllowsSd(void).
--self-test runs the wiring check against mutated sources that each break one
of W1-W4, and requires every one to be reported.

What this does NOT prove: that the skipped DEINIT is never needed. That is the
argument in sd_ArmNeedsDeinit's comment and the PR, and the hardware leg in
daqifi-python-test-suite exercises it (STANDBY setters, power-up, a session).

Usage: check_1362_standby_deinit.py [--out BIN] | --self-test
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hash_function as hf                                  # noqa: E402
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                          function_span)

SRC = os.path.join(HERE, os.pardir, os.pardir, "firmware", "src")
SDMGR = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.c")
SDMGR_H = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.h")
APP_C = os.path.join(SRC, "app_freertos.c")
APP_H = os.path.join(SRC, "app_freertos.h")
POWER_H = os.path.join(SRC, "HAL", "Power", "PowerStates.h")  # #1481: moved from PowerApi.h

DECIDE = "sd_ArmNeedsDeinit"
PRED = "app_SDCard_PowerAllowsSd"
IMPL = "sd_UpdateSettingsImpl"
TASK = "app_SDCardTask"


class Refused(Exception):
    pass


def read(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        return fh.read().replace("\r\n", "\n")


def extract_def(src, name, path):
    """`<signature> { body }` of the ONE definition of `name`, by balanced
    braces over comment-stripped text. Used for the predicate, whose callers sit
    inside `case X: { ... }` blocks that hash_function.extract's call contract
    refuses to vouch for; the decision helper goes through hash_function."""
    code = strip_comments(src)
    defs = list(re.finditer(r"^[A-Za-z_][\w \t\*]*\b%s\s*\([^;{]*\)\s*\{"
                            % re.escape(name), code, re.M))
    if len(defs) != 1:
        raise Refused("%d definitions of %s in %s, need 1"
                      % (len(defs), name, path))
    span = function_span(code[defs[0].start():], name)
    return code[defs[0].start():defs[0].start() + span[1] + 1]


def enum_block(text, typename, path):
    """The `typedef enum { ... } typename;` block, verbatim."""
    m = re.search(r"typedef\s+enum\s*\{[^}]*\}\s*%s\s*;" % re.escape(typename),
                  strip_comments(text))
    if not m:
        raise Refused("no typedef enum %s in %s" % (typename, path))
    return m.group(0)


def enum_names(block):
    inner = block[block.index("{") + 1:block.rindex("}")]
    names = [re.match(r"\s*([A-Za-z_]\w*)", p).group(1)
             for p in inner.split(",") if p.strip()]
    if not names:
        raise Refused("empty enum")
    return names


SCAFFOLD = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/*@@MODE_ENUM@@*/
/*@@POWER_ENUM@@*/
typedef struct { volatile POWER_STATE powerState; } tPowerData;
enum { BOARDDATA_POWER_DATA = 7 };
static tPowerData g_power;
static int g_power_null;
static void *BoardData_Get(int what, int index) {
    (void) index;
    return (what == BOARDDATA_POWER_DATA && !g_power_null) ? &g_power : NULL;
}

/*@@FUNCS@@*/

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


def cases(modes, powers):
    out = []
    for m in modes:
        for idle in (0, 1):
            for pw in (0, 1):
                want = not (m == "SD_CARD_MANAGER_MODE_NONE" and idle and not pw)
                out.append('expect(%s(%s, %s, %s), %s, "decide_%s_idle%d_pw%d");'
                           % (DECIDE, m, "true" if idle else "false",
                              "true" if pw else "false",
                              "true" if want else "false", m, idle, pw))
    for p in powers:
        want = p in ("POWERED_UP", "POWERED_UP_EXT_DOWN")
        out.append('g_power_null = 0; g_power.powerState = %s; '
                   'expect(%s(), %s, "pred_%s");'
                   % (p, PRED, "true" if want else "false", p))
    out.append('g_power_null = 1; expect(%s(), false, "pred_null_record"); '
               'g_power_null = 0;' % PRED)
    return "\n    ".join(out)


# (name, function, old, new, the case it must fail)
MUTANTS = (
    ("idle_not_required", DECIDE, "managerIdle &&", "",
     "decide_SD_CARD_MANAGER_MODE_NONE_idle0_pw0"),
    ("power_not_required", DECIDE, "&&\n             !powerAllowsSd", "",
     "decide_SD_CARD_MANAGER_MODE_NONE_idle1_pw1"),
    ("power_inverted", DECIDE, "!powerAllowsSd", "powerAllowsSd",
     "decide_SD_CARD_MANAGER_MODE_NONE_idle1_pw0"),
    ("skips_an_arm_too", DECIDE, "(mode == SD_CARD_MANAGER_MODE_NONE)",
     "(mode != SD_CARD_MANAGER_MODE_WRITE)",
     "decide_SD_CARD_MANAGER_MODE_READ_idle1_pw0"),
    ("ext_down_not_powered", PRED,
     "||\n            pPowerState->powerState == POWERED_UP_EXT_DOWN", "",
     "pred_POWERED_UP_EXT_DOWN"),
    ("null_record_is_powered", PRED, "(pPowerState != NULL) &&",
     "(pPowerState == NULL) ||", "pred_null_record"),
)


def compile_run(funcs, mode_enum, power_enum, case_text, workdir, tag):
    text = (SCAFFOLD.replace("/*@@MODE_ENUM@@*/", mode_enum)
            .replace("/*@@POWER_ENUM@@*/", power_enum)
            .replace("/*@@FUNCS@@*/", funcs)
            .replace("/*@@CASES@@*/", case_text))
    src = os.path.join(workdir, "t1362_%s.c" % tag)
    exe = os.path.join(workdir, "t1362_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cmd = [os.environ.get("CC", "gcc"), "-std=gnu11", "-O0", "-g", "-Wall",
           "-Wextra", "-o", exe, src]
    if tag == "base":
        cmd.insert(1, "-Werror")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    return rp.returncode, rp.stdout, exe


# ---------------------------------------------------------------- wiring
CALL_RE = (r"\b%s\s*\(\s*gpSDCardSettings\s*->\s*mode\s*,\s*"
           r"sd_card_manager_IsIdle\s*\(\s*\)\s*,\s*%s\s*\(\s*\)\s*\)"
           % (DECIDE, PRED))
GUARD_RE = (r"if\s*\(\s*gpSDCardSettings\s*!=\s*NULL\s*\)\s*\{\s*"
            r"const\s+bool\s+needsDeinit\s*=\s*" + CALL_RE + r"\s*;\s*"
            r"if\s*\(\s*!\s*needsDeinit\s*\)\s*\{\s*return\s+true\s*;\s*\}\s*\}")


def wiring(mgr_c, app_c, app_h):
    findings = []
    mc = strip_comments(mgr_c)
    span = function_span(mc, IMPL)
    if span is None:
        return ["W1: %s definition not found" % IMPL]
    body = mc[span[0]:span[1]]
    calls = re.findall(r"\b%s\s*\(" % DECIDE, body)
    guard = re.search(GUARD_RE, body)
    if len(calls) != 1 or guard is None:
        findings.append("W1: %s does not call %s(gpSDCardSettings->mode, "
                        "sd_card_manager_IsIdle(), %s()) exactly once as the "
                        "guard of an early `return true;`" % (IMPL, DECIDE, PRED))
    else:
        copy = re.search(r"\bmemcpy\s*\(\s*gpSDCardSettings\s*,\s*pSettings\b",
                         body)
        flag = re.search(r"\bgSdTeardownRequested\s*=\s*true\s*;", body)
        stores = list(re.finditer(r"currentProcessState\s*=\s*"
                                  r"SD_CARD_MANAGER_PROCESS_STATE_DEINIT\s*;",
                                  body))
        if copy is None or copy.start() > guard.start():
            findings.append("W2: the skip is not after the settings copy")
        if flag is None or flag.start() < guard.end():
            findings.append("W2: the skip is not before gSdTeardownRequested")
        if not stores or stores[-1].start() < guard.end():
            findings.append("W2: the skip is not before the DEINIT store")
    ac = strip_comments(app_c)
    tspan = function_span(ac, TASK)
    if tspan is None:
        findings.append("W3: %s definition not found" % TASK)
    else:
        tb = ac[tspan[0]:tspan[1]]
        m = re.search(r"case\s+APP_SD_STATE_WAIT_POWER_UP\s*:(.*?)"
                      r"case\s+APP_SD_STATE_\w+\s*:", tb, re.S)
        wcase = m.group(1) if m else ""
        cyc = wcase.find("DRV_SDSPI_MediaPowerCycled")
        use = re.search(r"if\s*\(\s*%s\s*\(\s*\)\s*\)" % PRED, wcase)
        if not m or use is None or cyc < 0 or use.start() > cyc:
            findings.append("W3: the WAIT_POWER_UP case does not leave on %s()"
                            % PRED)
        if re.search(r"powerState\s*==\s*POWERED_UP\b", wcase):
            findings.append("W3: the WAIT_POWER_UP case open-codes the power "
                            "test")
    if not re.search(r"\bbool\s+%s\s*\(\s*void\s*\)\s*;" % PRED,
                     strip_comments(app_h)):
        findings.append("W4: app_freertos.h does not declare %s(void)" % PRED)
    return findings


WIRING_MUTANTS = (
    ("call_removed", "mgr",
     "                sd_ArmNeedsDeinit(gpSDCardSettings->mode,",
     "                sd_ArmNeedsDeinitX(gpSDCardSettings->mode,", "W1"),
    ("idle_hardcoded", "mgr", "sd_card_manager_IsIdle(),\n",
     "true,\n", "W1"),
    ("no_early_return", "mgr",
     "if (!needsDeinit) {\n            return true;",
     "if (!needsDeinit) {\n            (void)0;", "W1"),
    ("skip_after_deinit_store", "mgr", None, None, "W2"),
    ("task_open_codes_power", "app",
     "if (app_SDCard_PowerAllowsSd()) {   /* #1362: one definition */",
     "if (pPowerState != NULL && pPowerState->powerState == POWERED_UP) {",
     "W3"),
    ("no_declaration", "hdr", "bool app_SDCard_PowerAllowsSd(void);",
     "bool app_SDCard_PowerAllowsSdX(void);", "W4"),
)


def move_skip_after_store(mgr):
    """Mutant: the same guard, moved after the DEINIT store."""
    m = re.search(r"    /\* #1362: neither.*?return true;\n        \}\n    \}\n", mgr,
                  re.S)
    if not m:
        raise Refused("self-test: the #1362 guard block was not found")
    guard = m.group(0)
    rest = mgr[:m.start()] + mgr[m.end():]
    anchor = ("    gSDCardData.currentProcessState = "
              "SD_CARD_MANAGER_PROCESS_STATE_DEINIT;\n    return true;\n}\n\n"
              "bool sd_card_manager_UpdateSettings(")
    if rest.count(anchor) != 1:
        raise Refused("self-test: the DEINIT store anchor was not found once")
    head, tail = anchor.split("    return true;\n}", 1)
    return rest.replace(anchor, head + guard + "    return true;\n}" + tail)


def wiring_self_test():
    mgr, app, hdr = read(SDMGR), read(APP_C), read(APP_H)
    base = wiring(mgr, app, hdr)
    if base:
        for f in base:
            print("self-test: the real tree fails: " + f)
        return False
    ok = True
    for name, which, old, new, want in WIRING_MUTANTS:
        srcs = {"mgr": mgr, "app": app, "hdr": hdr}
        if old is None:
            srcs["mgr"] = move_skip_after_store(mgr)
        else:
            if srcs[which].count(old) != 1:
                raise Refused("self-test mutant %s: text found %d times"
                              % (name, srcs[which].count(old)))
            srcs[which] = srcs[which].replace(old, new)
        got = wiring(srcs["mgr"], srcs["app"], srcs["hdr"])
        hit = any(f.startswith(want + ":") for f in got)
        print("  wiring mutant %-24s -> %s" % (
            name, "reported (%s)" % want if hit else "MISSED %s" % got))
        ok = ok and hit
    return ok


def main(argv):
    if argv[1:] == ["--self-test"]:
        return 0 if wiring_self_test() else 1
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    if not wiring_self_test():
        return 1
    mgr, app = read(SDMGR), read(APP_C)
    findings = wiring(mgr, app, read(APP_H))
    for f in findings:
        print("PIN FAILED: " + f)
    if findings:
        return 1
    print("wiring: W1-W4 hold")
    mode_enum = enum_block(read(SDMGR_H), "sd_card_manager_mode_t", SDMGR_H)
    power_enum = enum_block(read(POWER_H), "POWER_STATE", POWER_H)
    case_text = cases(enum_names(mode_enum), enum_names(power_enum))
    bodies = {}
    b = hf.extract(mgr, "x %s(" % DECIDE)
    if b is None:
        raise Refused("no definition of %s in %s" % (DECIDE, SDMGR))
    bodies[DECIDE] = b
    bodies[PRED] = extract_def(app, PRED, APP_C)
    with tempfile.TemporaryDirectory(prefix="t1362_") as wd:
        funcs = bodies[DECIDE] + "\n\n" + bodies[PRED]
        rc, out, base_exe = compile_run(funcs, mode_enum, power_enum,
                                        case_text, wd, "base")
        if rc != 0:
            sys.stdout.write(out)
            print("BASELINE FAILED")
            return 1
        print("baseline: %s" % out.strip().splitlines()[-1])
        survived = []
        for name, fn, old, new, case in MUTANTS:
            if bodies[fn].count(old) != 1:
                raise Refused("mutant %s: text found %d times, need 1"
                              % (name, bodies[fn].count(old)))
            mb = dict(bodies)
            mb[fn] = bodies[fn].replace(old, new)
            rc, out, _ = compile_run(mb[DECIDE] + "\n\n" + mb[PRED], mode_enum,
                                     power_enum, case_text, wd, "m")
            killed = rc != 0 and ("[FAIL] %s:" % case) in out
            print("  mutant %-24s -> %s" % (
                name, "killed (%s)" % case if killed else "SURVIVED"))
            if not killed:
                survived.append(name)
        if survived:
            print("SURVIVING MUTANTS: %s" % survived)
            return 1
        if out_exe:
            shutil.copyfile(base_exe, out_exe)
            shutil.copymode(base_exe, out_exe)
    print("OK: %d behaviour mutants killed; wiring pinned" % len(MUTANTS))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
