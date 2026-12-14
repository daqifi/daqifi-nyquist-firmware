#!/usr/bin/env python3
"""#1385: a USB SD:LISt? whose opener left (DTR 0 -> 1) sends nothing to the
new opener -- neither listing bytes nor the success path's line ending.

Two sites carry the rule, and this pins both:

  WAIT  sd_card_manager_WaitForCompletionPumped checks the reopen latch
        (UsbCdc_ReopenAbandonInCommand) on every failed slice, BEFORE it
        pumps, and stops pumping once it has fired.
  LIST  SCPI_StorageSDListDir re-checks the latch after the wait returns
        true and before the success path marks output (line_open = TRUE).
        The wait's success return skips its own check (audit r2): an edge in
        the slice the listing completes in, or after it, is only seen here.
        The re-check's branch returns OK, pushes no error and marks no
        output, and it is USB only (`!listOverTcp`).

Source shape only; the drop itself is UsbCdc_ReopenDropWrites, and the wire
result is the companion bench test. --self-test runs the rules on fixtures;
--mutants proves each rule fails on the defect it guards.
"""

import argparse
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_1399_list_timeout_framing import (  # noqa: E402  one copy of the parser helpers
    brace_body, function_body, strip_comments)

WAIT_SIG = r"^bool\s+sd_card_manager_WaitForCompletionPumped\s*\([^)]*\)\s*"
LIST_SIG = r"^scpi_result_t\s+SCPI_StorageSDListDir\s*\([^)]*\)\s*"
RECHECK_RE = re.compile(r"if\s*\(\s*!\s*listOverTcp\s*&&\s*"
                        r"UsbCdc_ReopenAbandonInCommand\s*\(\s*\)\s*\)")


def check_wait(src):
    try:
        body = function_body(strip_comments(src), WAIT_SIG)
    except ValueError as e:
        return ["WAIT: %s" % e]
    m = re.search(r"\bfor\s*\(\s*;\s*;\s*\)", body)
    if m is None:
        return ["WAIT: no for (;;) loop in WaitForCompletionPumped"]
    loop = brace_body(body, m.end())
    chk = re.search(r"if\s*\(\s*pump\s*&&\s*UsbCdc_ReopenAbandonInCommand\s*\(\s*\)\s*\)", loop)
    pumpc = re.search(r"\bUsbCdc_PumpWrite\s*\(", loop)
    if chk is None:
        return ["WAIT: the loop no longer checks `pump && UsbCdc_ReopenAbandonInCommand()`"]
    out = []
    if not re.search(r"\bpump\s*=\s*false\s*;", brace_body(loop, chk.end())):
        out.append("WAIT: the latch check no longer stops pumping (pump = false)")
    if pumpc is None or pumpc.start() < chk.start():
        out.append("WAIT: the latch must be checked BEFORE UsbCdc_PumpWrite()")
    return out


def check_list(src):
    try:
        body = function_body(strip_comments(src), LIST_SIG)
    except ValueError as e:
        return ["LIST: %s" % e]
    t = re.search(r"if\s*\(\s*!\s*sd_card_manager_WaitForCompletionPumped\s*\(", body)
    if t is None:
        return ["LIST: no `!sd_card_manager_WaitForCompletionPumped(` branch"]
    after = body.index("{", t.end()) + len(brace_body(body, t.end()))   # end of the timeout branch
    rest = body[after:]
    mark = re.search(r"context\s*->\s*line_open\s*=\s*TRUE", rest)
    hits = list(RECHECK_RE.finditer(body))
    if len(hits) != 1:
        return ["LIST: expected exactly one `if (!listOverTcp && "
                "UsbCdc_ReopenAbandonInCommand())` in SCPI_StorageSDListDir, "
                "found %d" % len(hits)]
    rc = RECHECK_RE.search(rest)
    if rc is None or mark is None or rc.start() > mark.start():
        return ["LIST: the re-check must sit after the wait's timeout branch and "
                "before the success path's `context->line_open = TRUE`"]
    br = brace_body(rest, rc.end())
    out = []
    if not re.search(r"\bresult\s*=\s*SCPI_RES_OK\s*;", br) or \
            not re.search(r"\bgoto\s+__exit_point\s*;", br):
        out.append("LIST: the re-check branch must set result = SCPI_RES_OK and "
                   "goto __exit_point")
    if re.search(r"\bSCPI_ErrorPush\s*\(", br):
        out.append("LIST: the re-check branch pushes an error into the NEW "
                   "session's queue")
    if re.search(r"context\s*->\s*(line_open|unit_output|msg_payload|first_output)\s*=", br):
        out.append("LIST: the re-check branch marks output, so the parser's "
                   "line ending reaches the new opener")
    return out


def check(sd_manager, sd_scpi):
    return check_wait(sd_manager) + check_list(sd_scpi)


def mutate(src, old, new):
    nl = "\r\n" if "\r\n" in src else "\n"
    old, new = old.replace("\n", nl), new.replace("\n", nl)
    if src.count(old) != 1:
        raise ValueError("mutant anchor found %d times: %r" % (src.count(old), old[:60]))
    return src.replace(old, new)


RECHECK = ("    if (!listOverTcp && UsbCdc_ReopenAbandonInCommand()) {\n"
           "        result = SCPI_RES_OK;\n"
           "        goto __exit_point;\n"
           "    }\n")
MUTANTS = [
    ("list", "re-check removed (audit r2's HIGH)", RECHECK, ""),
    ("list", "re-check keyed on TCP", "if (!listOverTcp && UsbCdc_ReopenAbandonInCommand())",
     "if (listOverTcp && UsbCdc_ReopenAbandonInCommand())"),
    ("list", "re-check pushes an error",
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1115",
     "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n"
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1115"),
    ("list", "re-check marks output (the trailing CRLF)",
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1115",
     "        context->line_open = TRUE;\n"
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1115"),
    ("list", "re-check falls through to the success path",
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1115",
     "        result = SCPI_RES_OK;\n    }\n\n    /* #1115"),
    ("list", "re-check after the line is marked",
     RECHECK + "\n    /* #1115", "\n    /* #1115"),
    ("wait", "loop check removed",
     "        if (pump && UsbCdc_ReopenAbandonInCommand()) {\n            pump = false;\n        }\n", ""),
    ("wait", "loop check keeps pumping",
     "        if (pump && UsbCdc_ReopenAbandonInCommand()) {\n            pump = false;\n        }\n",
     "        if (pump && UsbCdc_ReopenAbandonInCommand()) {\n            (void)0;\n        }\n"),
    ("wait", "pump before the check",
     "        if (pump && UsbCdc_ReopenAbandonInCommand()) {\n            pump = false;\n        }\n"
     "        if (pump) {\n            UsbCdc_PumpWrite();\n        }\n",
     "        if (pump) {\n            UsbCdc_PumpWrite();\n        }\n"
     "        if (pump && UsbCdc_ReopenAbandonInCommand()) {\n            pump = false;\n        }\n"),
]


def run_mutants(sd_manager, sd_scpi):
    bad = 0
    for which, name, old, new in MUTANTS:
        try:
            if which == "list":
                probs = check(sd_manager, mutate(sd_scpi, old, new))
            else:
                probs = check(mutate(sd_manager, old, new), sd_scpi)
        except ValueError as e:
            print("mutant SETUP FAILED: %s: %s" % (name, e)); bad += 1; continue
        if probs:
            print("mutant killed: %s" % name)
        else:
            print("mutant SURVIVED: %s" % name); bad += 1
    print("mutants: %d, %d failure(s)" % (len(MUTANTS), bad))
    return bad == 0


FIX_WAIT = """bool sd_card_manager_WaitForCompletionPumped(uint32_t timeoutMs) {
    bool pump = toUsb;
    for (;;) {
        if (xSemaphoreTake(gSDCardData.opCompleteSemaphore, slice) == pdTRUE) {
            return true;
        }
        if (pump && UsbCdc_ReopenAbandonInCommand()) {
            pump = false;
        }
        if (pump) {
            UsbCdc_PumpWrite();
        }
    }
}
"""
FIX_LIST = """scpi_result_t SCPI_StorageSDListDir(scpi_t * context) {
    if (!sd_card_manager_WaitForCompletionPumped(SCPI_SD_LIST_TIMEOUT_MS)) {
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

""" + RECHECK + """
    /* #1115 */
    context->line_open = TRUE;
    result = SCPI_RES_OK;
__exit_point:
    return result;
}
"""


def self_test():
    fails = 0
    def ok(name, cond):
        nonlocal fails
        print(("ok   " if cond else "FAIL ") + name)
        fails += (not cond)
    ok("fixtures pass", check(FIX_WAIT, FIX_LIST) == [])
    ok("fixtures carry every mutant anchor", run_mutants(FIX_WAIT, FIX_LIST))
    ok("a CRLF source is read the same", check(FIX_WAIT.replace("\n", "\r\n"),
                                              FIX_LIST.replace("\n", "\r\n")) == [])
    ok("a second re-check is refused",
       check_list(FIX_LIST.replace(RECHECK, RECHECK + RECHECK)) != [])
    ok("a re-check in a comment does not count",
       check_list(FIX_LIST.replace(RECHECK, "/* " + RECHECK.replace("*/", "") + " */\n")) != [])
    print("self-test: %d failure(s)" % fails)
    return fails == 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--sd-manager", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)),
        "../../firmware/src/services/sd_card_services/sd_card_manager.c"))
    ap.add_argument("--sd-scpi", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)),
        "../../firmware/src/services/SCPI/SCPIStorageSD.c"))
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--mutants", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return 0 if self_test() else 1
    mgr = open(a.sd_manager, newline="").read()
    scpi = open(a.sd_scpi, newline="").read()
    if a.mutants:
        return 0 if run_mutants(mgr, scpi) else 1
    probs = check(mgr, scpi)
    for p in probs:
        print("check-1385: " + p)
    if not probs:
        print("check-1385: the USB SD:LISt? reopen rule holds (WAIT, LIST)")
    return 1 if probs else 0


if __name__ == "__main__":
    sys.exit(main())
