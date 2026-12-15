#!/usr/bin/env python3
"""#1385: a USB SD:LISt? whose opener left (DTR 0 -> 1) arms nothing for the
new opener once the reopen is latched -- neither listing bytes nor the success
path's line ending. A transfer armed before the edge may still complete to the
new opener (at most one dmaWriteBufferSize); it cannot be zero, because a host
can read an armed transfer before it raises DTR, the only reopen signal.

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

  FLUSH SCPI_USB_Flush (UsbCdc.c) checks the latch BEFORE UsbCdc_Flush and,
        when it is set, returns OK without flushing (audit r3): the parser
        closes even an EMPTY successful query's line, so LIST's early return
        alone still sent a CRLF. The branch neither flushes nor pushes.
  LATCH the latch cannot outlive its edge, or every USB reply would be
        dropped. Tree-wide exactly one set (`dtrOpenEdge = true`) and one
        clear (`= false`); the clear is the first statement inside
        UsbCdc_ServiceReopenEdge's `if (client->dtrOpenEdge)`, ahead of the
        recovery (so it clears whatever the recovery returns). USB commands
        reach SCPI_Input only through UsbCdc_FinalizeRead (the only feeder of
        the USB console), FinalizeRead is called once, and that call is
        directly preceded by UsbCdc_ServiceReopenEdge; ProcessState also
        services the edge first thing on every pass.
  WRITE while the latch is set nothing is armed (audit r4: the #572
        write pump sent a compound line's later output to the new opener).
        UsbCdc_ScpiWrite's FIRST statement is
        `if (UsbCdc_CallerIsUsbTask() && UsbCdc_ReopenDropInCommand())`,
        whose branch is exactly `UsbCdc_ReopenSwallowWrite(len); return len;`;
        UsbCdc_BeginWrite has exactly one `if (client->dtrOpenEdge)`, ahead of
        its queue access, whose branch drops only on the USB task and returns
        true.
  SUBMIT BeginWrite is the only way out, so its gate is sufficient: the USB
        queue is consumed (CircularBuf_ProcessBytes on a wCirbuf) only inside
        UsbCdc_BeginWrite in UsbCdc.c, the driver write USB_DEVICE_CDC_Write
        appears exactly once in the tree, inside UsbCdc_Wrapper_Write, and the
        wrapper is named only by its definition and its one registration.
  ARM   the arm decision is atomic with the edge (audit r5: BeginWrite's
        check runs before its wMutex wait, so an edge could land between the
        check and the arm). UsbCdc_Wrapper_Write has exactly one
        `if (gRunTimeUsbSttings.dtrOpenEdge)`, after its first
        `taskENTER_CRITICAL()` with no `taskEXIT_CRITICAL()` in between, ahead
        of `writeInProgress = true` and of USB_DEVICE_CDC_Write; its branch is
        exactly `taskEXIT_CRITICAL(); return 0;` (taking nothing, so the bytes
        stay queued for the edge service). The DTR handler runs in the USB
        interrupt, at priority 1 (below configMAX_SYSCALL_INTERRUPT_PRIORITY),
        so the critical section excludes it.
  IDLE  the latch clears even when the new opener sends nothing: the USB task
        (app_USBDeviceTask, app_freertos.c) loops on exactly
        `UsbCdc_ProcessState(); vTaskDelay(1);`, never waiting on RX, and
        ProcessState services the edge first (LATCH). So a latch outlives
        its edge by at most one pass plus one tick (1 ms) once no command is
        running; anything that could block that loop would starve all USB
        output behind the submit gate (WRITE).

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
    failed = re.search(r"if\s*\(\s*!\s*listed\s*\)", rest)
    if failed is not None and failed.start() < rc.start():
        return ["LIST: the re-check must come before the `!listed` branch (#1474), "
                "which pushes an error: after a reopen the queue is the NEW session's"]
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


FLUSH_SIG = r"^static\s+scpi_result_t\s+SCPI_USB_Flush\s*\([^)]*\)\s*"
FLUSH_RE = re.compile(r"if\s*\(\s*UsbCdc_ReopenDropInCommand\s*\(\s*\)\s*\)")


def check_flush(src):
    try:
        body = function_body(strip_comments(src), FLUSH_SIG)
    except ValueError as e:
        return ["FLUSH: %s" % e]
    hits = list(FLUSH_RE.finditer(body))
    fl = re.search(r"\bUsbCdc_Flush\s*\(", body)
    if len(hits) != 1:
        return ["FLUSH: expected exactly one `if (UsbCdc_ReopenDropInCommand())` "
                "in SCPI_USB_Flush, found %d" % len(hits)]
    if fl is None or fl.start() < hits[0].start():
        return ["FLUSH: the latch must be checked BEFORE UsbCdc_Flush()"]
    br = brace_body(body, hits[0].end())[1:-1]      # inside the braces
    out = []
    if not re.fullmatch(r"\s*return\s+SCPI_RES_OK\s*;\s*", br):
        out.append("FLUSH: the latched branch must be exactly `return SCPI_RES_OK;` "
                   "(no flush, no error)")
    return out


SW_SIG = r"^static\s+size_t\s+UsbCdc_ScpiWrite\s*\([^)]*\)\s*(?=\{)"
BW_SIG = r"^static\s+bool\s+UsbCdc_BeginWrite\s*\([^)]*\)\s*(?=\{)"
SW_RE = re.compile(r"\s*if\s*\(\s*UsbCdc_CallerIsUsbTask\s*\(\s*\)\s*&&\s*"
                   r"UsbCdc_ReopenDropInCommand\s*\(\s*\)\s*\)\s*")
BW_RE = re.compile(r"if\s*\(\s*client\s*->\s*dtrOpenEdge\s*\)\s*")
BW_BRANCH = re.compile(r"\s*if\s*\(\s*UsbCdc_CallerIsUsbTask\s*\(\s*\)\s*\)\s*\{\s*"
                       r"\(\s*void\s*\)\s*UsbCdc_ReopenDropInCommand\s*\(\s*\)\s*;\s*\}"
                       r"\s*return\s+true\s*;\s*")


def check_write(src):
    code = strip_comments(src)
    out = []
    try:
        sw = function_body(code, SW_SIG)[1:-1]
        bw = function_body(code, BW_SIG)[1:-1]
    except ValueError as e:
        return ["WRITE: %s" % e]
    m = SW_RE.match(sw)
    if m is None:
        out.append("WRITE: UsbCdc_ScpiWrite's first statement must be "
                   "`if (UsbCdc_CallerIsUsbTask() && UsbCdc_ReopenDropInCommand())`")
    else:
        br = brace_body(sw, m.end())[1:-1]
        if not re.fullmatch(r"\s*UsbCdc_ReopenSwallowWrite\s*\(\s*len\s*\)\s*;"
                            r"\s*return\s+len\s*;\s*", br):
            out.append("WRITE: UsbCdc_ScpiWrite's latched branch must be exactly "
                       "`UsbCdc_ReopenSwallowWrite(len); return len;`")
    hits = list(BW_RE.finditer(bw))
    if len(hits) != 1:
        return out + ["WRITE: expected exactly one `if (client->dtrOpenEdge)` in "
                      "UsbCdc_BeginWrite, found %d" % len(hits)]
    first_q = min([x.start() for x in (re.search(r"\bxSemaphoreTake\s*\(", bw),
                                       re.search(r"\bCircularBuf_ProcessBytes\s*\(", bw)) if x]
                  or [len(bw)])
    if hits[0].start() > first_q:
        out.append("WRITE: UsbCdc_BeginWrite must check the latch BEFORE touching the queue")
    if not BW_BRANCH.fullmatch(brace_body(bw, hits[0].end())[1:-1]):
        out.append("WRITE: UsbCdc_BeginWrite's latched branch must drop only on the USB "
                   "task and return true")
    return out


WRAP_SIG = r"^int\s+UsbCdc_Wrapper_Write\s*\([^)]*\)\s*(?=\{)"
ARM_RE = re.compile(r"if\s*\(\s*gRunTimeUsbSttings\s*\.\s*dtrOpenEdge\s*\)\s*")


def check_arm(src):
    try:
        w = function_body(strip_comments(src), WRAP_SIG)[1:-1]
    except ValueError as e:
        return ["ARM: %s" % e]
    hits = list(ARM_RE.finditer(w))
    if len(hits) != 1:
        return ["ARM: expected exactly one `if (gRunTimeUsbSttings.dtrOpenEdge)` in "
                "UsbCdc_Wrapper_Write, found %d" % len(hits)]
    h = hits[0]
    out = []
    enter = re.search(r"\btaskENTER_CRITICAL\s*\(\s*\)\s*;", w)
    if enter is None or enter.end() > h.start():
        out.append("ARM: the latch check must come after the wrapper's taskENTER_CRITICAL()")
    elif re.search(r"\btaskEXIT_CRITICAL\s*\(", w[enter.end():h.start()]):
        out.append("ARM: the critical section is left before the latch check")
    for what, pat in (("`writeInProgress = true`", r"\bwriteInProgress\s*=\s*true\s*;"),
                      ("USB_DEVICE_CDC_Write", r"\bUSB_DEVICE_CDC_Write\s*\(")):
        m = re.search(pat, w)
        if m is None or m.start() < h.start():
            out.append("ARM: the latch check must come before %s" % what)
    if not re.fullmatch(r"\s*taskEXIT_CRITICAL\s*\(\s*\)\s*;\s*return\s+0\s*;\s*",
                        brace_body(w, h.end())[1:-1]):
        out.append("ARM: the latched branch must be exactly `taskEXIT_CRITICAL(); return 0;`")
    return out


TASK_FILE = "app_freertos.c"
TASK_SIG = r"^static\s+void\s+app_USBDeviceTask\s*\([^)]*\)\s*(?=\{)"
LOOP_RE = re.compile(r"while\s*\(\s*(1|true)\s*\)\s*")


def check_idle(others):
    src = others.get(TASK_FILE)
    if src is None:
        return ["IDLE: %s not found" % TASK_FILE]
    try:
        body = function_body(strip_comments(src), TASK_SIG)
    except ValueError as e:
        return ["IDLE: %s" % e]
    loops = list(LOOP_RE.finditer(body))
    if len(loops) != 1:
        return ["IDLE: expected exactly one `while (1)` in app_USBDeviceTask, found %d"
                % len(loops)]
    lb = brace_body(body, loops[0].end())[1:-1]
    if not re.fullmatch(r"\s*UsbCdc_ProcessState\s*\(\s*\)\s*;\s*vTaskDelay\s*\(\s*1\s*\)\s*;\s*", lb):
        return ["IDLE: the USB task loop must be exactly `UsbCdc_ProcessState(); vTaskDelay(1);`"
                " -- anything else can hold a latched reopen, and all USB output, indefinitely"]
    return []


VENDORED_USB = "config/default/usb/"


def check_submit(usb, others):
    code = strip_comments(usb)
    out = []
    try:
        bw = function_body(code, BW_SIG)
    except ValueError as e:
        return ["SUBMIT: %s" % e]
    pb = r"CircularBuf_ProcessBytes\s*\(\s*&\s*[\w.>-]*wCirbuf\b"
    if len(re.findall(pb, code)) != len(re.findall(pb, bw)):
        out.append("SUBMIT: the USB queue is consumed outside UsbCdc_BeginWrite")
    cdcw = r"\bUSB_DEVICE_CDC_Write\s*\("
    # The vendored Harmony stack defines and declares it; every OTHER file is a
    # caller, and there must be exactly one call.
    callers = {k: t for k, t in others.items() if not k.startswith(VENDORED_USB)}
    n_cdc = len(re.findall(cdcw, code)) + sum(
        len(re.findall(cdcw, strip_comments(t))) for t in callers.values())
    try:
        wrap = function_body(code, r"^int\s+UsbCdc_Wrapper_Write\s*\([^)]*\)\s*(?=\{)")
    except ValueError as e:
        return out + ["SUBMIT: %s" % e]
    if n_cdc != 1 or len(re.findall(cdcw, wrap)) != 1:
        out.append("SUBMIT: USB_DEVICE_CDC_Write must appear exactly once, inside "
                   "UsbCdc_Wrapper_Write (found %d)" % n_cdc)
    n_wrap = len(re.findall(r"\bUsbCdc_Wrapper_Write\b", code)) + sum(
        len(re.findall(r"\bUsbCdc_Wrapper_Write\b", strip_comments(t))) for t in others.values())
    if n_wrap != 2:
        out.append("SUBMIT: UsbCdc_Wrapper_Write is named %d times; expected its definition "
                   "and its one registration" % n_wrap)
    return out


ESR_SIG = r"^static\s+void\s+UsbCdc_ServiceReopenEdge\s*\([^)]*\)\s*"
PS_SIG = r"^void\s+UsbCdc_ProcessState\s*\([^)]*\)\s*"
FR_SIG = r"^static\s+bool\s+UsbCdc_FinalizeRead\s*\([^)]*\)\s*"
CC_SIG = r"^static\s+int\s+microrl_commandComplete\s*\([^)]*\)\s*"
SET_RE = re.compile(r"\bdtrOpenEdge\s*=\s*true\s*;")
CLR_RE = re.compile(r"\bdtrOpenEdge\s*=\s*false\s*;")
ANY_W_RE = re.compile(r"\bdtrOpenEdge\s*(=[^=]|\+=|-=|\|=|&=|\^=)")


def check_latch(usb, others):
    """`others`: {relative path: source} for every other firmware file."""
    code = strip_comments(usb)
    out = []
    sets, clrs = len(SET_RE.findall(code)), len(CLR_RE.findall(code))
    if sets != 1 or clrs != 1 or len(ANY_W_RE.findall(code)) != 2:
        out.append("LATCH: UsbCdc.c must write dtrOpenEdge exactly twice "
                   "(one `= true`, one `= false`); found %d set, %d clear, %d writes"
                   % (sets, clrs, len(ANY_W_RE.findall(code))))
    for rel, src in sorted(others.items()):
        if ANY_W_RE.search(strip_comments(src)):
            out.append("LATCH: %s writes dtrOpenEdge" % rel)
    try:
        esr = function_body(code, ESR_SIG)
        ps = function_body(code, PS_SIG)[1:-1]
        fr = function_body(code, FR_SIG)
        cc = function_body(code, CC_SIG)
    except ValueError as e:
        return out + ["LATCH: %s" % e]
    m = re.search(r"if\s*\(\s*client\s*->\s*dtrOpenEdge\s*\)", esr)
    if m is None or not re.match(r"\s*client\s*->\s*dtrOpenEdge\s*=\s*false\s*;",
                                 brace_body(esr, m.end())[1:-1]):
        out.append("LATCH: the clear must be the FIRST statement inside "
                   "UsbCdc_ServiceReopenEdge's `if (client->dtrOpenEdge)`")
    if not re.match(r"\s*UsbCdc_ServiceReopenEdge\s*\(\s*&\s*gRunTimeUsbSttings\s*\)\s*;", ps):
        out.append("LATCH: ProcessState must service the edge first thing on every pass")
    calls = [x for x in re.finditer(r"\bUsbCdc_FinalizeRead\s*\(", code)
             if not re.match(r"\s*UsbCdc_FinalizeRead\s*\(\s*UsbCdcData_t", code[x.start():])]
    if len(calls) != 1 or calls[0].start() < code.index(ps):
        out.append("LATCH: UsbCdc_FinalizeRead must be called exactly once, in "
                   "ProcessState (found %d calls)" % len(calls))
    elif not re.search(r"UsbCdc_ServiceReopenEdge\s*\(\s*&\s*gRunTimeUsbSttings\s*\)\s*;\s*"
                       r"(UsbCdc_ServiceSessionReset\s*\(\s*&\s*gRunTimeUsbSttings\s*\)\s*;\s*)?"
                       r"UsbCdc_FinalizeRead\s*\(\s*&\s*gRunTimeUsbSttings\s*\)\s*;", ps):
        out.append("LATCH: the FinalizeRead call is not directly preceded by "
                   "UsbCdc_ServiceReopenEdge")
    feeds = len(re.findall(r"\bmicrorl_insert_char\s*\(\s*&\s*client\s*->\s*console", code))
    if feeds == 0 or feeds != len(re.findall(r"\bmicrorl_insert_char\s*\(", code)) or \
            feeds != len(re.findall(r"\bmicrorl_insert_char\s*\(", fr)):
        out.append("LATCH: the USB console is fed outside UsbCdc_FinalizeRead")
    if len(re.findall(r"\bSCPI_Input\s*\(", code)) != 1 or \
            len(re.findall(r"\bSCPI_Input\s*\(", cc)) != 1:
        out.append("LATCH: SCPI_Input must appear exactly once in UsbCdc.c, in "
                   "microrl_commandComplete")
    return out


def load_others(root):
    others = {}
    for dp, _, fs in os.walk(root):
        for f in fs:
            if f.endswith((".c", ".h")):
                full = os.path.join(dp, f)
                rel = os.path.relpath(full, root).replace(os.sep, "/")
                if rel != "services/UsbCdc/UsbCdc.c":
                    others[rel] = open(full, newline="", errors="replace").read()
    return others


def check(sd_manager, sd_scpi, usb=None, others=None):
    out = check_wait(sd_manager) + check_list(sd_scpi)
    if usb is not None:
        out += (check_flush(usb) + check_latch(usb, others or {}) + check_write(usb)
                + check_submit(usb, others or {}) + check_arm(usb)
                + check_idle(others or {}))
    return out


def mutate(src, old, new):
    """One edit, or with `new` None, `old` is a list of (old, new) applied in
    order -- a mutant that MOVES a statement is two edits."""
    nl = "\r\n" if "\r\n" in src else "\n"
    for o, n in (old if new is None else [(old, new)]):
        o, n = o.replace("\n", nl), n.replace("\n", nl)
        if src.count(o) != 1:
            raise ValueError("mutant anchor found %d times: %r" % (src.count(o), o[:60]))
        src = src.replace(o, n)
    return src


RECHECK = ("    if (!listOverTcp && UsbCdc_ReopenAbandonInCommand()) {\n"
           "        result = SCPI_RES_OK;\n"
           "        goto __exit_point;\n"
           "    }\n")
MUTANTS = [
    ("list", "re-check removed (audit r2's HIGH)", RECHECK, ""),
    ("list", "re-check keyed on TCP", "if (!listOverTcp && UsbCdc_ReopenAbandonInCommand())",
     "if (listOverTcp && UsbCdc_ReopenAbandonInCommand())"),
    ("list", "re-check pushes an error",
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1474",
     "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n"
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1474"),
    ("list", "re-check marks output (the trailing CRLF)",
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1474",
     "        context->line_open = TRUE;\n"
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1474"),
    ("list", "re-check falls through to the success path",
     "        result = SCPI_RES_OK;\n        goto __exit_point;\n    }\n\n    /* #1474",
     "        result = SCPI_RES_OK;\n    }\n\n    /* #1474"),
    ("list", "re-check after the line is marked",
     RECHECK + "\n    /* #1474", "\n    /* #1474"),
    ("list", "re-check after the #1474 failure branch",
     [(RECHECK + "\n    /* #1474", "\n    /* #1474"),
      ("    /* #1115: the listing completed",
       RECHECK + "\n    /* #1115: the listing completed")], None),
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


FLUSHCHK = ("    if (UsbCdc_ReopenDropInCommand()) {\n"
            "        return SCPI_RES_OK;\n"
            "    }\n")
MUTANTS += [
    ("usb", "flush check removed (audit r3's HIGH)", FLUSHCHK, ""),
    ("usb", "flush check still flushes", FLUSHCHK,
     "    if (UsbCdc_ReopenDropInCommand()) {\n"
     "        (void)UsbCdc_Flush(&gRunTimeUsbSttings);\n"
     "        return SCPI_RES_OK;\n    }\n"),
    ("usb", "flush check falls through to the flush", FLUSHCHK,
     "    if (UsbCdc_ReopenDropInCommand()) {\n        (void)0;\n    }\n"),
    ("usb", "latch clear moved after the recovery",
     "        client->dtrOpenEdge = false;\n        UsbCdc_ReopenRecover(client);\n",
     "        UsbCdc_ReopenRecover(client);\n        client->dtrOpenEdge = false;\n"),
    ("usb", "latch clear made conditional on the recovery",
     "        client->dtrOpenEdge = false;\n        UsbCdc_ReopenRecover(client);\n",
     "        UsbCdc_ReopenRecover(client);\n"
     "        if (gUsbReopenAborts) { client->dtrOpenEdge = false; }\n"),
    ("usb", "pre-dispatch edge service removed",
     "                    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);   /* fw#1361 */\n"
     "                    UsbCdc_ServiceSessionReset(&gRunTimeUsbSttings);\n"
     "                    UsbCdc_FinalizeRead",
     "                    UsbCdc_ServiceSessionReset(&gRunTimeUsbSttings);\n"
     "                    UsbCdc_FinalizeRead"),
    ("usb", "top-of-pass edge service removed",
     "void UsbCdc_ProcessState() {\n\n    UsbCdc_ServiceReopenEdge(&gRunTimeUsbSttings);   /* fw#1361 item 4 */\n",
     "void UsbCdc_ProcessState() {\n\n"),
    ("usb", "a second latch set", "                    gRunTimeUsbSttings.dtrOpenEdge = true;\n",
     "                    gRunTimeUsbSttings.dtrOpenEdge = true;\n"
     "                    gRunTimeUsbSttings.dtrOpenEdge = true;\n"),
]


SWCHK = ("    if (UsbCdc_CallerIsUsbTask() && UsbCdc_ReopenDropInCommand()) {\n"
         "        UsbCdc_ReopenSwallowWrite(len);\n"
         "        return len;\n"
         "    }\n")
BWCHK = ("    if (client->dtrOpenEdge) {\n"
         "        if (UsbCdc_CallerIsUsbTask()) {\n"
         "            (void)UsbCdc_ReopenDropInCommand();\n"
         "        }\n"
         "        return true;\n"
         "    }\n")
MUTANTS += [
    ("usb", "write gate removed (audit r4's HIGH)", SWCHK, ""),
    ("usb", "write gate queues anyway", SWCHK,
     "    if (UsbCdc_CallerIsUsbTask() && UsbCdc_ReopenDropInCommand()) {\n"
     "        UsbCdc_ReopenSwallowWrite(len);\n    }\n"),
    ("usb", "write gate after the enqueue",
     SWCHK + "    size_t n = UsbCdc_WriteToBuffer(NULL, data, len);\n",
     "    size_t n = UsbCdc_WriteToBuffer(NULL, data, len);\n" + SWCHK),
    ("usb", "submit gate removed", BWCHK, ""),
    ("usb", "submit gate drops from any task", BWCHK,
     "    if (client->dtrOpenEdge) {\n"
     "        (void)UsbCdc_ReopenDropInCommand();\n        return true;\n    }\n"),
    ("usb", "submit gate falls through to the submit", BWCHK,
     "    if (client->dtrOpenEdge) {\n"
     "        if (UsbCdc_CallerIsUsbTask()) {\n"
     "            (void)UsbCdc_ReopenDropInCommand();\n        }\n    }\n"),
    ("usb", "a second submit path (the queue drained elsewhere)",
     "bool UsbCdc_FlushWriteBuffer(void) {\n",
     "static void UsbCdc_Sneak(UsbCdcData_t* client) {\n"
     "    USB_DEVICE_CDC_RESULT r;\n"
     "    CircularBuf_ProcessBytes(&client->wCirbuf, NULL, 64, &r);\n}\n\n"
     "bool UsbCdc_FlushWriteBuffer(void) {\n"),
]


LOOP = "        UsbCdc_ProcessState();\n        vTaskDelay(1);\n"
ARMCHK = ("    if (gRunTimeUsbSttings.dtrOpenEdge) {\n"
          "        taskEXIT_CRITICAL();\n"
          "        return 0;\n"
          "    }\n")
ENTER = ("    // Begin atomic section to prevent race conditions with concurrent writes\n"
         "    taskENTER_CRITICAL();\n")
CLAIM = "    gRunTimeUsbSttings.writeInProgress = true;\n"
MUTANTS += [
    ("usb", "arm check removed (audit r5's HIGH)", ARMCHK, ""),
    ("usb", "arm check before the critical section",
     [(ARMCHK, ""), (ENTER, "    if (gRunTimeUsbSttings.dtrOpenEdge) {\n"
                            "        return 0;\n    }\n" + ENTER)], None),
    ("usb", "arm check in a critical section left first", ARMCHK,
     "    taskEXIT_CRITICAL();\n" + ARMCHK.replace("        taskEXIT_CRITICAL();\n", "")
     + "    taskENTER_CRITICAL();\n"),
    ("usb", "arm check after the claim", [(ARMCHK, ""), (CLAIM, CLAIM + ARMCHK)], None),
    ("usb", "arm check takes the bytes it refuses", ARMCHK,
     ARMCHK.replace("return 0;", "return (int)len;")),
]


MUTANTS += [
    ("tree:" + TASK_FILE, "USB task waits for RX before each pass", LOOP,
     "        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);\n" + LOOP),
    ("tree:" + TASK_FILE, "USB task loop no longer runs ProcessState", LOOP,
     "        vTaskDelay(1);\n"),
]


def run_mutants(sd_manager, sd_scpi, usb=None, others=None):
    # Control first: a mutant "killed" by a check that already fails on the
    # unmutated source proves nothing.
    ctl = check(sd_manager, sd_scpi, usb, others)
    if ctl:
        print("mutants: CONTROL FAILS, no mutant is meaningful: %s" % ctl)
        return False
    bad = 0
    for which, name, old, new in MUTANTS:
        if which != "list" and which != "wait" and usb is None:
            continue
        try:
            if which == "list":
                probs = check(sd_manager, mutate(sd_scpi, old, new), usb, others)
            elif which == "usb":
                probs = check(sd_manager, sd_scpi, mutate(usb, old, new), others)
            elif which.startswith("tree:"):
                rel = which[len("tree:"):]
                mo = dict(others or {})
                mo[rel] = mutate(mo.get(rel, ""), old, new)
                probs = check(sd_manager, sd_scpi, usb, mo)
            else:
                probs = check(mutate(sd_manager, old, new), sd_scpi, usb, others)
        except ValueError as e:
            print("mutant SETUP FAILED: %s: %s" % (name, e)); bad += 1; continue
        if probs:
            print("mutant killed: %s" % name)
        else:
            print("mutant SURVIVED: %s" % name); bad += 1
    n = sum(1 for m in MUTANTS if usb is not None or m[0] in ("list", "wait"))
    print("mutants: %d, %d failure(s)" % (n, bad))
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
    /* #1474 */
    if (!listed) {
        SCPI_ExecutionError(context, "x");
        result = SCPI_RES_ERR;
        goto __exit_point;
    }

    /* #1115: the listing completed */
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
    ok("LATCH: a write to the latch in another file is refused",
       any("writes dtrOpenEdge" in p for p in check_latch(
           "", {"x/y.c": "void f(void) { g.dtrOpenEdge = true; }"})))
    ok("LATCH: a comparison is not a write",
       not any("writes dtrOpenEdge" in p for p in check_latch(
           "", {"x/y.c": "bool f(void) { return g.dtrOpenEdge == true; }"})))
    ok("FLUSH: a check after the flush is refused", check_flush(
       "static scpi_result_t SCPI_USB_Flush(scpi_t * context) {\n"
       "    UsbCdc_Flush(&g);\n" + FLUSHCHK + "}\n") != [])
    wrap = ("int UsbCdc_Wrapper_Write(uint8_t* buf, uint32_t len) {\n" + ENTER + ARMCHK
            + "    if (busy) {\n        taskEXIT_CRITICAL();\n        return -1;\n    }\n"
            + CLAIM + "    taskEXIT_CRITICAL();\n"
            "    r = USB_DEVICE_CDC_Write(0, &h, b, len, 1);\n    return (int)len;\n}\n")
    ok("ARM: the fixture wrapper passes", check_arm(wrap) == [])
    ok("ARM: a check only in a comment is refused",
       check_arm(wrap.replace(ARMCHK, "/* " + ARMCHK + " */\n")) != [])
    ok("ARM: a check after an exit and re-entry is refused", check_arm(wrap.replace(
       ARMCHK, "    taskEXIT_CRITICAL();\n    taskENTER_CRITICAL();\n" + ARMCHK)) != [])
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
    ap.add_argument("--usb", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)),
        "../../firmware/src/services/UsbCdc/UsbCdc.c"))
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--mutants", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return 0 if self_test() else 1
    mgr = open(a.sd_manager, newline="").read()
    scpi = open(a.sd_scpi, newline="").read()
    usb = open(a.usb, newline="", errors="replace").read()
    others = load_others(os.path.normpath(os.path.join(os.path.dirname(a.usb), "../..")))
    if a.mutants:
        return 0 if run_mutants(mgr, scpi, usb, others) else 1
    probs = check(mgr, scpi, usb, others)
    for p in probs:
        print("check-1385: " + p)
    if not probs:
        print("check-1385: the USB SD:LISt? reopen rule holds "
              "(WAIT, LIST, FLUSH, LATCH, WRITE, SUBMIT, ARM, IDLE)")
    return 1 if probs else 0


if __name__ == "__main__":
    sys.exit(main())
