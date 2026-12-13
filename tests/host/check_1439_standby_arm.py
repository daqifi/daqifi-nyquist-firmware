#!/usr/bin/env python3
"""#1439: an SD operation must not be ARMED while the device is not powered.

Before the fix, CRC, GET, LISt?, BENCHmark, DELete, FORmat and SPACe? all armed
in STANDBY. app_SDCardTask parks in WAIT_POWER_UP and pumps nothing, so a
waiting command sat out its timeout (LISt? measured 10.1 s) and answered -200,
and the DEINIT the arm stored read as busy, so SD:ENAble 0 was refused until
power-up. GET, CRC and FORmat return OK without waiting: a GET armed in STANDBY
answered OK, delivered nothing (then or after power-up), and left the same
busy state.

The predicate is app_SDCard_PowerAllowsSd() (#1362), the one app_SDCardTask
leaves WAIT_POWER_UP on. check_1362_standby_deinit.py already compiles it
against the real enums and kills its mutants, so this check is WIRING only.

Strict by design: a power-up that is requested but not yet applied is refused
too. Allowing it was measured (3/3, on main and on a first version of this fix)
to return a silent empty listing, because the mount loses the SPI bus to WiFi
init.

WIRING (comment-stripped source):
  W1  sd_UpdateSettingsImpl() refuses an arm (mode != NONE) when
      !app_SDCard_PowerAllowsSd(), in the #589 gate, ahead of the settings
      copy, so the refused mode is never published;
  W2  SD_RefuseIfSuspended() (SCPIStorageSD.c) refuses first on
      !app_SDCard_PowerAllowsSd(), pushing an error and returning true;
  W3  CENSUS: every SCPIStorageSD.c function that writes a non-NONE SD mode
      calls SD_RefuseIfSuspended() before that write, except the ones in
      DEFERRED_ARMS below, each with its reason.
--self-test runs the wiring check against mutated sources that each break one
of W1-W3, and requires every one to be reported.

What this does NOT prove: that the device answers as intended. The hardware
leg is in daqifi-python-test-suite (an SD operation in STANDBY answers -200 at
once, and SD:ENAble 0 is then still accepted).

Usage: check_1439_standby_arm.py [--out STAMP] | --self-test
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                          function_span)
from check_1362_standby_deinit import Refused, read         # noqa: E402

SRC = os.path.join(HERE, os.pardir, os.pardir, "firmware", "src")
SDMGR = os.path.join(SRC, "services", "sd_card_services", "sd_card_manager.c")
SCPISD = os.path.join(SRC, "services", "SCPI", "SCPIStorageSD.c")

PRED = "app_SDCard_PowerAllowsSd"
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

# ---------------------------------------------------------------- wiring
def body_of(code, name):
    span = function_span(code, name)
    return None if span is None else code[span[0]:span[1]]


def functions_defined(code):
    """Names of the top-level function DEFINITIONS in comment-stripped code."""
    return re.findall(r"^[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\s*\([^;{]*\)\s*\{",
                      code, re.M)


ARM_RE = re.compile(r"->\s*mode\s*=\s*SD_CARD_MANAGER_MODE_(?!NONE\b)\w+\s*;")


def wiring(mgr_c, sd_c):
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

    return findings


WIRING_MUTANTS = (
    ("gate_drops_power", "mgr",
     "SpiBusHealth_IsSdSuspended() ||\n         unpowered)",
     "SpiBusHealth_IsSdSuspended())", "W1"),
    ("unpowered_hardcoded", "mgr",
     "const bool unpowered = !app_SDCard_PowerAllowsSd();",
     "const bool unpowered = false;", "W1"),
    ("scpi_check_removed", "sd", "if (!app_SDCard_PowerAllowsSd()) {",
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
)


def wiring_self_test():
    srcs0 = {"mgr": read(SDMGR), "sd": read(SCPISD)}
    base = wiring(srcs0["mgr"], srcs0["sd"])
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
        got = wiring(srcs["mgr"], srcs["sd"])
        hit = any(f.startswith(want + ":") for f in got)
        print("  wiring mutant %-24s -> %s" % (
            name, "reported (%s)" % want if hit else "MISSED %s" % got))
        ok = ok and hit
    return ok


def main(argv):
    if argv[1:] == ["--self-test"]:
        return 0 if wiring_self_test() else 1
    out = None
    if "--out" in argv:
        out = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out):
            os.remove(out)
    if not wiring_self_test():
        return 1
    findings = wiring(read(SDMGR), read(SCPISD))
    for f in findings:
        print("PIN FAILED: " + f)
    if findings:
        return 1
    print("OK: wiring W1-W3 pinned; %d wiring mutants reported"
          % len(WIRING_MUTANTS))
    if out:
        # A runnable stamp, so the Makefile's `run` target re-checks nothing
        # stale: it re-runs this check itself.
        with open(out, "w", encoding="utf-8", newline="\n") as fh:
            fh.write("#!/bin/sh\nexec python3 %s\n"
                     % os.path.join(HERE, "check_1439_standby_arm.py"))
        os.chmod(out, 0o755)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
