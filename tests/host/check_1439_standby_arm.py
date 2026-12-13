#!/usr/bin/env python3
"""#1439: an SD operation must not be ARMED in STANDBY with no power-up pending.

Before the fix, CRC, GET, LISt?, BENCHmark, DELete, FORmat and SPACe? all armed
in STANDBY. app_SDCardTask parks in WAIT_POWER_UP and pumps nothing, so a
waiting command sat out its timeout (LISt? measured 10.1 s) and answered -200,
and the DEINIT the arm stored read as busy, so SD:ENAble 0 was refused until
power-up. GET, CRC and FORmat return OK without waiting: a GET armed in STANDBY
answered OK, delivered nothing (then or after power-up), and left the same
busy state.

Neither app_freertos.c nor sd_card_manager.c is host-compilable, so this check
does two things, as check_1362_standby_deinit.py does.

BEHAVIOUR. It extracts the REAL sd_PowerAllowsArm() and
app_SDCard_PowerAllowsArm() from app_freertos.c, compiles them against the REAL
POWER_STATE and POWER_STATE_REQUEST enums (parsed out of PowerApi.h), and runs
every state x request, plus a NULL power record. Each behaviour mutant must
fail a named case.

WIRING (comment-stripped source):
  W1  sd_UpdateSettingsImpl() refuses an arm (mode != NONE) when
      !app_SDCard_PowerAllowsArm(), in the #589 gate, ahead of the settings
      copy, so the refused mode is never published;
  W2  SD_RefuseIfSuspended() (SCPIStorageSD.c) refuses first on
      !app_SDCard_PowerAllowsArm(), pushing an error and returning true;
  W3  CENSUS: every SCPIStorageSD.c function that writes a non-NONE SD mode
      calls SD_RefuseIfSuspended() before that write, except the ones in
      DEFERRED_ARMS below, each with its reason;
  W4  app_freertos.h declares app_SDCard_PowerAllowsArm(void);
  W5  app_SDCard_PowerAllowsArm() reads requestedPowerState BEFORE powerState
      (Power_UpdateState stores the state up before clearing the request, so
      only that order cannot see STANDBY with nothing pending mid-power-up).
--self-test runs the wiring check against mutated sources that each break one
of W1-W5, and requires every one to be reported.

What this does NOT prove: that the device answers as intended. The hardware
leg is in daqifi-python-test-suite (an SD operation in STANDBY answers -200 at
once, and SD:ENAble 0 is then still accepted).

Usage: check_1439_standby_arm.py [--out BIN] | --self-test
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
from check_1362_standby_deinit import (Refused, read,       # noqa: E402
                                       extract_def, enum_block, enum_names)

SRC = os.path.join(HERE, os.pardir, os.pardir, "firmware", "src")
SDMGR = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.c")
SCPISD = os.path.join(SRC, "services", "SCPI", "SCPIStorageSD.c")
APP_C = os.path.join(SRC, "app_freertos.c")
APP_H = os.path.join(SRC, "app_freertos.h")
POWER_H = os.path.join(SRC, "HAL", "Power", "PowerApi.h")

PURE = "sd_PowerAllowsArm"
PRED = "app_SDCard_PowerAllowsArm"
IMPL = "sd_UpdateSettingsImpl"
GUARD = "SD_RefuseIfSuspended"

# Functions that write a non-NONE mode WITHOUT calling SD_RefuseIfSuspended,
# and why that is safe. Anything else that arms must call it.
DEFERRED_ARMS = {
    # The tagged GET's deferred arm, at the end of the command line. The GET
    # entry point (SCPI_StorageSDGetData) ran SD_RefuseIfSuspended when the
    # command was parsed; a power drop in between is refused by W1's backstop
    # inside sd_UpdateSettingsImpl, which SD_ArmOrRefuse reports as -200.
    "SCPI_StorageSDGetLineEnd":
        "deferred arm of a GET whose entry point already checked; W1 backstop",
}

SCAFFOLD = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/*@@STATE_ENUM@@*/
/*@@REQ_ENUM@@*/
typedef struct {
    volatile POWER_STATE powerState;
    volatile POWER_STATE_REQUEST requestedPowerState;
} tPowerData;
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

POWERED = ("POWERED_UP", "POWERED_UP_EXT_DOWN")
PENDING = ("DO_POWER_UP", "DO_POWER_UP_EXT_DOWN")


def cases(states, requests):
    out = []
    for s in states:
        for r in requests:
            want = s in POWERED or r in PENDING
            for fn, call in (("pure", "%s(%s, %s)" % (PURE, s, r)),
                             ("pred", "%s()" % PRED)):
                out.append('g_power_null = 0; g_power.powerState = %s; '
                           'g_power.requestedPowerState = %s; '
                           'expect(%s, %s, "%s_%s_%s");'
                           % (s, r, call, "true" if want else "false",
                              fn, s, r))
    out.append('g_power_null = 1; expect(%s(), false, "pred_null_record"); '
               'g_power_null = 0;' % PRED)
    return "\n    ".join(out)


# (name, function, old, new, the case it must fail)
MUTANTS = (
    ("pending_up_ignored", PURE, "request == DO_POWER_UP ||", "",
     "pure_STANDBY_DO_POWER_UP"),
    ("pending_ext_down_ignored", PURE, " || request == DO_POWER_UP_EXT_DOWN",
     "", "pure_STANDBY_DO_POWER_UP_EXT_DOWN"),
    ("ext_down_not_powered", PURE, "|| state == POWERED_UP_EXT_DOWN", "",
     "pure_POWERED_UP_EXT_DOWN_NO_CHANGE"),
    ("down_request_counts", PURE, "request == DO_POWER_UP_EXT_DOWN",
     "request != NO_CHANGE", "pure_STANDBY_DO_POWER_DOWN"),
    ("null_record_allows", PRED, "return false;", "return true;",
     "pred_null_record"),
    # Not a swap of the two arguments: both enums number their "on" values 1
    # and 2 and the predicate is symmetric over them, so a swap is an
    # equivalent mutant. This one drops the request on the way in.
    ("pred_ignores_request", PRED, "return %s(state, request);" % PURE,
     "return %s(state, NO_CHANGE);" % PURE, "pred_STANDBY_DO_POWER_UP"),
)


def compile_run(funcs, state_enum, req_enum, case_text, workdir, tag):
    text = (SCAFFOLD.replace("/*@@STATE_ENUM@@*/", state_enum)
            .replace("/*@@REQ_ENUM@@*/", req_enum)
            .replace("/*@@FUNCS@@*/", funcs)
            .replace("/*@@CASES@@*/", case_text))
    src = os.path.join(workdir, "t1439_%s.c" % tag)
    exe = os.path.join(workdir, "t1439_%s" % tag)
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
def body_of(code, name):
    span = function_span(code, name)
    return None if span is None else code[span[0]:span[1]]


def functions_defined(code):
    """Names of the top-level function DEFINITIONS in comment-stripped code."""
    return re.findall(r"^[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\s*\([^;{]*\)\s*\{",
                      code, re.M)


ARM_RE = re.compile(r"->\s*mode\s*=\s*SD_CARD_MANAGER_MODE_(?!NONE\b)\w+\s*;")


def wiring(mgr_c, sd_c, app_c, app_h):
    findings = []
    mc = strip_comments(mgr_c)
    body = body_of(mc, IMPL)
    if body is None:
        return ["W1: %s definition not found" % IMPL]
    decl = re.search(r"const\s+bool\s+unpowered\s*=\s*!\s*%s\s*\(\s*\)\s*;"
                     % PRED, body)
    gate = re.search(r"if\s*\(\s*pSettings\s*!=\s*NULL\s*&&\s*pSettings\s*->"
                     r"\s*mode\s*!=\s*SD_CARD_MANAGER_MODE_NONE\s*&&\s*\(([^;{]*)"
                     r"\)\s*\)\s*\{", body)
    copy = re.search(r"\bmemcpy\s*\(\s*gpSDCardSettings\s*,\s*pSettings\b", body)
    if (decl is None or gate is None or decl.start() > gate.start()
            or not re.search(r"\|\|\s*unpowered\b", gate.group(1))):
        findings.append("W1: the #589 arm gate in %s does not refuse on "
                        "!%s()" % (IMPL, PRED))
    elif copy is None or copy.start() < gate.start():
        findings.append("W1: the power refusal is not ahead of the settings "
                        "copy")

    sc = strip_comments(sd_c)
    gbody = body_of(sc, GUARD)
    m = gbody and re.search(r"if\s*\(\s*!\s*%s\s*\(\s*\)\s*\)\s*\{([^}]*)\}"
                            % PRED, gbody)
    other = gbody and gbody.find("app_SDCard_SpiOwnedByWifi")
    if (not m or "SCPI_ErrorPush" not in m.group(1)
            or not re.search(r"return\s+true\s*;", m.group(1))
            or other is None or other < 0 or m.start() > other):
        findings.append("W2: %s does not refuse first on !%s()" % (GUARD, PRED))

    for fn in sorted(set(functions_defined(sc))):
        if fn == GUARD:
            continue
        b = body_of(sc, fn)
        arm = b and ARM_RE.search(b)
        if not arm:
            continue
        g = re.search(r"\b%s\s*\(" % GUARD, b)
        if fn in DEFERRED_ARMS:
            continue
        if g is None or g.start() > arm.start():
            findings.append("W3: %s arms an SD operation without calling %s "
                            "first" % (fn, GUARD))
    for fn in DEFERRED_ARMS:
        b = body_of(sc, fn)
        if b is None or not ARM_RE.search(b):
            findings.append("W3: DEFERRED_ARMS lists %s, which no longer arms "
                            "-- remove the entry" % fn)

    if not re.search(r"\bbool\s+%s\s*\(\s*void\s*\)\s*;" % PRED,
                     strip_comments(app_h)):
        findings.append("W4: app_freertos.h does not declare %s(void)" % PRED)

    ac = strip_comments(app_c)
    pb = body_of(ac, PRED)
    req = pb and pb.find("->requestedPowerState")
    st = pb and pb.find("->powerState")
    if not pb or req is None or st is None or req < 0 or st < 0 or req > st:
        findings.append("W5: %s does not read requestedPowerState before "
                        "powerState" % PRED)
    return findings


WIRING_MUTANTS = (
    ("gate_drops_power", "mgr",
     "SpiBusHealth_IsSdSuspended() ||\n         unpowered)",
     "SpiBusHealth_IsSdSuspended())", "W1"),
    ("unpowered_hardcoded", "mgr",
     "const bool unpowered = !app_SDCard_PowerAllowsArm();",
     "const bool unpowered = false;", "W1"),
    ("scpi_check_removed", "sd", "if (!app_SDCard_PowerAllowsArm()) {",
     "if (0) {", "W2"),
    ("scpi_check_no_error", "sd",
     "SYST:POW:STAT 1 first\\r\\n\",\n              cmd);\n"
     "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);",
     "SYST:POW:STAT 1 first\\r\\n\",\n              cmd);", "W2"),
    ("list_skips_guard", "sd",
     "if (SD_RefuseIfSuspended(context, \"LISt\")) {",
     "if (0) {", "W3"),
    ("format_skips_guard", "sd",
     "if (SD_RefuseIfSuspended(context, \"FORmat\")) {",
     "if (0) {", "W3"),
    ("no_declaration", "hdr", "bool app_SDCard_PowerAllowsArm(void);",
     "bool app_SDCard_PowerAllowsArmX(void);", "W4"),
    ("state_read_first", "app",
     "    const POWER_STATE_REQUEST request = pPowerState->requestedPowerState;\n"
     "    const POWER_STATE state = pPowerState->powerState;\n",
     "    const POWER_STATE state = pPowerState->powerState;\n"
     "    const POWER_STATE_REQUEST request = pPowerState->requestedPowerState;\n",
     "W5"),
)


def wiring_self_test():
    srcs0 = {"mgr": read(SDMGR), "sd": read(SCPISD), "app": read(APP_C),
             "hdr": read(APP_H)}
    base = wiring(srcs0["mgr"], srcs0["sd"], srcs0["app"], srcs0["hdr"])
    if base:
        for f in base:
            print("self-test: the real tree fails: " + f)
        return False
    ok = True
    for name, which, old, new, want in WIRING_MUTANTS:
        srcs = dict(srcs0)
        if srcs[which].count(old) != 1:
            raise Refused("self-test mutant %s: text found %d times"
                          % (name, srcs[which].count(old)))
        srcs[which] = srcs[which].replace(old, new)
        got = wiring(srcs["mgr"], srcs["sd"], srcs["app"], srcs["hdr"])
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
    app = read(APP_C)
    findings = wiring(read(SDMGR), read(SCPISD), app, read(APP_H))
    for f in findings:
        print("PIN FAILED: " + f)
    if findings:
        return 1
    print("wiring: W1-W5 hold")
    power_h = read(POWER_H)
    state_enum = enum_block(power_h, "POWER_STATE", POWER_H)
    req_enum = enum_block(power_h, "POWER_STATE_REQUEST", POWER_H)
    case_text = cases(enum_names(state_enum), enum_names(req_enum))
    bodies = {PURE: extract_def(app, PURE, APP_C),
              PRED: extract_def(app, PRED, APP_C)}
    with tempfile.TemporaryDirectory(prefix="t1439_") as wd:
        rc, out, base_exe = compile_run(bodies[PURE] + "\n\n" + bodies[PRED],
                                        state_enum, req_enum, case_text, wd,
                                        "base")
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
            rc, out, _ = compile_run(mb[PURE] + "\n\n" + mb[PRED], state_enum,
                                     req_enum, case_text, wd, "m")
            killed = rc != 0 and ("[FAIL] %s:" % case) in out
            print("  mutant %-26s -> %s" % (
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
