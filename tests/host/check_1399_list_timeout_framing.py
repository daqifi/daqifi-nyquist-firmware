#!/usr/bin/env python3
"""#1399: the SD:LISt? timeout frames its error against the bytes that reached
the wire -- pin the production WIRING of Util/SdReplyFraming.h.

test_1003_1010_compound_error_line.c compiles the helper itself and proves
what it does with a stalled listing. It cannot prove the device CALLS it.
This checker pins the three places that make the helper load-bearing:

  RECORD   sd_card_manager_DataReadyCB() (app_freertos.c), for a listing
           only (`isList`, from `mode == SD_CARD_MANAGER_MODE_LIST_DIRECTORY`),
           sets BUSY in the word before its transport write; then, still
           before the write, stops (clears BUSY, sd_card_manager_AbortTransfer,
           returns) if SdReplyFraming_IsClosed(gSdReplyFramingClosed,
           gSdReplyFraming) (audit r3: nothing of a closed listing may follow
           the timeout's snapshot); after the write and before it acts on the
           result, publishes SdReplyFraming_AfterAttempt(gSdReplyFraming,
           chunk, bytesWritten) -- the accepted prefix, BUSY cleared in the
           same store (audit r1: a word published later than the ring write
           can be read stale by the higher-priority USB task). Those three,
           the declaration and sd_reply_FramingReset() are the only writes of
           gSdReplyFraming.
  SETTLE   sd_reply_FramingClose(gen) first stores
           gSdReplyFramingClosed = SdReplyFraming_ClosedWord(gen) (its only
           setter; the declaration and the reset's clear, audit r5, are the
           other writes), then waits (bounded loop,
           vTaskDelay) until SdReplyFraming_Settled() says so, reading the
           current word before the replaced one in each pass; if the wait
           runs out it returns SdReplyFraming_Unsettled(cur, prev, gen), cur
           read first -- never the flags with BUSY masked off (audit r4: a
           TCP attempt can sleep in the WINC driver past the bound).
  RESET    sd_reply_FramingReset() stores the word it replaces in
           gSdReplyFramingPrev BEFORE it writes the new generation (audit r2:
           a reader asleep across a second listing's reset must still find
           its own word). SCPI_StorageSDListDir() (SCPIStorageSD.c) calls it
           once, keeping the generation it returns, before it arms the listing
           (the `mode = SD_CARD_MANAGER_MODE_LIST_DIRECTORY` write).
  TIMEOUT  the `!sd_card_manager_WaitForCompletionPumped(...)` branch calls
           SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(<that gen>),
           &context->line_open, &context->unit_output, &context->msg_payload)
           before its SCPI_ErrorPush(), and does not assign line_open itself.

On main before #1399 all three are absent, so the check fails there.

Usage: check_1399_list_timeout_framing.py --app APP_FREERTOS_C --sd SCPISTORAGESD_C
       [--mutants] | --self-test
"""
import argparse
import re
import sys


def strip_comments(src):
    """Remove // and /* */ comments and blank string-literal CONTENT (a quoted
    call must not satisfy a structural check). Newlines are preserved."""
    out = []
    i, n = 0, len(src)
    while i < n:
        two = src[i:i + 2]
        c = src[i]
        if two == "//":
            while i < n and src[i] != "\n":
                i += 1
        elif two == "/*":
            i += 2
            while i < n and src[i:i + 2] != "*/":
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
            i += 2
            out.append(" ")
        elif c in "\"'":
            q = c
            out.append(c)
            i += 1
            while i < n and src[i] != q:
                if src[i] == "\\":
                    out.append(" ")
                    i += 1
                out.append("\n" if i < n and src[i] == "\n" else " ")
                i += 1
            out.append(q)
            i += 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def brace_body(code, start):
    """Text of the {...} block whose '{' is the first one at or after start."""
    i = code.index("{", start)
    depth = 0
    for j in range(i, len(code)):
        if code[j] == "{":
            depth += 1
        elif code[j] == "}":
            depth -= 1
            if depth == 0:
                return code[i:j + 1]
    raise ValueError("unbalanced braces")


def function_body(code, signature_re):
    ms = list(re.finditer(signature_re, code, re.M))
    if len(ms) != 1:
        raise ValueError("expected exactly one definition of %r, found %d"
                         % (signature_re, len(ms)))
    return brace_body(code, ms[0].end())


WS = r"\s*"
RECORD_RE = re.compile(r"gSdReplyFraming" + WS + r"=" + WS
                       + r"SdReplyFraming_AfterAttempt" + WS + r"\(" + WS
                       + r"gSdReplyFraming" + WS + r"," + WS
                       + r"chunk" + WS + r"," + WS + r"bytesWritten" + WS + r"\)")
BUSY_RE = re.compile(r"gSdReplyFraming" + WS + r"=" + WS + r"gSdReplyFraming" + WS
                     + r"\|" + WS + r"SD_REPLY_FRAMING_BUSY")
CLOSED_RE = re.compile(r"if" + WS + r"\(" + WS + r"SdReplyFraming_IsClosed" + WS + r"\("
                       + WS + r"gSdReplyFramingClosed" + WS + r"," + WS
                       + r"gSdReplyFraming" + WS + r"\)" + WS + r"\)")
RECONCILE_RE = re.compile(
    r"SdReplyFraming_ReconcileTimeout" + WS + r"\(" + WS
    + r"sd_reply_FramingClose" + WS + r"\(" + WS + r"(?P<gen>[A-Za-z_]\w*)" + WS + r"\)"
    + WS + r"," + WS
    + r"&" + WS + r"context" + WS + r"->" + WS + r"line_open" + WS + r"," + WS
    + r"&" + WS + r"context" + WS + r"->" + WS + r"unit_output" + WS + r"," + WS
    + r"&" + WS + r"context" + WS + r"->" + WS + r"msg_payload" + WS + r"\)")


def check_app(src):
    problems = []
    code = strip_comments(src)
    writes = [m.start() for m in re.finditer(r"\bgSdReplyFraming\s*=(?!=)", code)]
    try:
        cb = function_body(code, r"^size_t\s+sd_card_manager_DataReadyCB\s*\(")
        reset = function_body(code, r"^uint32_t\s+sd_reply_FramingReset\s*\(")
        getter = function_body(code, r"^uint32_t\s+sd_reply_FramingClose\s*\(")
    except ValueError as e:
        return ["RECORD: %s" % e]
    calls = [m.start() for m in re.finditer(r"\bsd_reply_write_(?:usb|tcp)\s*\(", cb)]
    busy = BUSY_RE.search(cb)
    rec = RECORD_RE.search(cb)
    acted = re.search(r"if\s*\(\s*bytesWritten\s*>\s*0u?\s*\)", cb)
    closed = CLOSED_RE.search(cb)
    closed_body = brace_body(cb, closed.end()) if closed else ""
    gated = [m for m in re.finditer(r"if\s*\(\s*isList\s*\)\s*\{\s*", cb)]
    if re.search(r"\bisList\s*=\s*\(?\s*mode\s*==\s*SD_CARD_MANAGER_MODE_LIST_DIRECTORY", cb) is None:
        problems.append("RECORD: DataReadyCB has no `isList = (mode == "
                        "SD_CARD_MANAGER_MODE_LIST_DIRECTORY)`")
    if len(calls) != 2:
        problems.append("RECORD: DataReadyCB should make 2 transport write calls, "
                        "found %d" % len(calls))
    elif busy is None or busy.start() > min(calls):
        problems.append("RECORD: DataReadyCB does not set SD_REPLY_FRAMING_BUSY in "
                        "gSdReplyFraming before its transport write")
    elif (closed is None or closed.start() < busy.start() or closed.start() > min(calls)
            or re.search(r"\bsd_card_manager_AbortTransfer\s*\(", closed_body) is None
            or re.search(r"\breturn\b", closed_body) is None
            or re.search(r"gSdReplyFraming\s*=\s*gSdReplyFraming\s*&\s*~\s*"
                         r"SD_REPLY_FRAMING_BUSY", closed_body) is None):
        problems.append("RECORD: between setting BUSY and the transport write, "
                        "DataReadyCB must stop a closed listing: `if (SdReplyFraming_"
                        "IsClosed(gSdReplyFramingClosed, gSdReplyFraming))` clearing "
                        "BUSY, calling sd_card_manager_AbortTransfer() and returning")
    elif (len(gated) != 2 or rec is None
            or busy.start() != gated[0].end() or rec.start() != gated[1].end()):
        problems.append("RECORD: BUSY and the publish must each be the first "
                        "statement under `if (isList) {` (a GET must not touch a "
                        "listing's record)")
    elif rec is None:
        problems.append("RECORD: DataReadyCB does not publish gSdReplyFraming = "
                        "SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk, "
                        "bytesWritten)")
    elif rec.start() < max(calls) or acted is None or rec.start() > acted.start():
        problems.append("RECORD: the publish must follow both write calls and "
                        "precede `if (bytesWritten > 0)` (unconditional, so BUSY "
                        "is always cleared)")
    keep = re.search(r"\bgSdReplyFramingPrev\s*=\s*(\w+)\s*;", reset)
    newgen = re.search(r"\bgSdReplyFraming\s*=\s*\w+\s*<<\s*SD_REPLY_FRAMING_GEN_SHIFT\s*;",
                       reset)
    readcur = keep and re.search(r"\b%s\s*=\s*gSdReplyFraming\s*;" % re.escape(keep.group(1)),
                                 reset)
    clear = re.search(r"\bgSdReplyFramingClosed\s*=\s*0u?\s*;", reset)
    if clear is None or (newgen is not None and clear.start() > newgen.start()):
        problems.append("RESET: sd_reply_FramingReset() must clear "
                        "gSdReplyFramingClosed before it stores the new generation "
                        "(audit r5: a close must not survive a generation wrap)")
    if keep is None or newgen is None or readcur is None:
        problems.append("RESET: sd_reply_FramingReset() must keep the current word "
                        "in gSdReplyFramingPrev and store a new generation "
                        "(gen << SD_REPLY_FRAMING_GEN_SHIFT)")
    elif not (readcur.start() < keep.start() < newgen.start()):
        problems.append("RESET: sd_reply_FramingReset() must store "
                        "gSdReplyFramingPrev BEFORE the new generation")
    if re.search(r"\breturn\s+\w+\s*;", reset) is None:
        problems.append("RESET: sd_reply_FramingReset() does not return the "
                        "generation")
    loop = re.search(r"\bfor\s*\(", getter)
    body = brace_body(getter, loop.end()) if loop else ""
    rc = re.search(r"=\s*gSdReplyFraming\s*;", body)
    rp = re.search(r"=\s*gSdReplyFramingPrev\s*;", body)
    if (loop is None
            or re.search(r"\bSdReplyFraming_Settled\s*\(", body) is None
            or re.search(r"\bvTaskDelay\s*\(", body) is None):
        problems.append("SETTLE: sd_reply_FramingClose() does not wait (a bounded loop "
                        "with vTaskDelay) until SdReplyFraming_Settled()")
    elif rc is None or rp is None or rc.start() > rp.start():
        problems.append("SETTLE: each pass must read gSdReplyFraming before "
                        "gSdReplyFramingPrev")
    if loop is not None:
        tail = getter[getter.find(body, loop.end()) + len(body):]
        trc = re.search(r"=\s*gSdReplyFraming\s*;", tail)
        trp = re.search(r"=\s*gSdReplyFramingPrev\s*;", tail)
        if (re.search(r"\breturn\s+SdReplyFraming_Unsettled\s*\(\s*cur\s*,\s*prev"
                      r"\s*,\s*gen\s*\)\s*;", tail) is None
                or trc is None or trp is None or trc.start() > trp.start()):
            problems.append("SETTLE: when the wait runs out, sd_reply_FramingClose() "
                            "must read gSdReplyFraming, then gSdReplyFramingPrev, "
                            "and return SdReplyFraming_Unsettled(cur, prev, gen)")
        if re.search(r"~\s*SD_REPLY_FRAMING_BUSY", getter):
            problems.append("SETTLE: sd_reply_FramingClose() masks BUSY off -- an "
                            "attempt still in flight is not settled (audit r4)")
    close = re.search(r"\bgSdReplyFramingClosed\s*=\s*SdReplyFraming_ClosedWord\s*"
                      r"\(\s*gen\s*\)\s*;", getter)
    if close is None or (loop is not None and close.start() > loop.start()):
        problems.append("SETTLE: sd_reply_FramingClose() must store "
                        "gSdReplyFramingClosed = SdReplyFraming_ClosedWord(gen) "
                        "before it waits")
    # Writers: the declaration's initialiser, the reset, BUSY on, BUSY off on a
    # closed listing, the publish.
    decl = re.search(r"static\s+volatile\s+uint32_t\s+gSdReplyFraming\s*=", code)
    allowed = 1 + 3 + (1 if decl else 0)
    if len(writes) != allowed:
        problems.append("RECORD: gSdReplyFraming has %d writes, want %d (the "
                        "declaration, the reset, BUSY on, BUSY off when closed, "
                        "the publish)" % (len(writes), allowed))
    cwrites = re.findall(r"\bgSdReplyFramingClosed\s*=(?!=)", code)
    cdecl = re.search(r"static\s+volatile\s+uint32_t\s+gSdReplyFramingClosed\s*=", code)
    if len(cwrites) != 2 + (1 if cdecl else 0):
        problems.append("SETTLE: gSdReplyFramingClosed has %d writes; only the "
                        "declaration, sd_reply_FramingClose() and the reset's "
                        "clear may write it" % len(cwrites))
    return problems


def check_sd(src):
    problems = []
    code = strip_comments(src)
    try:
        body = function_body(code, r"^scpi_result_t\s+SCPI_StorageSDListDir\s*\(")
    except ValueError as e:
        return ["RESET: %s" % e]
    arm = re.search(r"pSDCardRuntimeConfig\s*->\s*mode\s*=\s*"
                    r"SD_CARD_MANAGER_MODE_LIST_DIRECTORY", body)
    resets = list(re.finditer(r"\b(?:const\s+)?uint32_t\s+(?P<gen>\w+)\s*=\s*"
                              r"sd_reply_FramingReset\s*\(\s*\)", body))
    calls = re.findall(r"\bsd_reply_FramingReset\s*\(", body)
    if arm is None:
        problems.append("RESET: SCPI_StorageSDListDir no longer arms "
                        "SD_CARD_MANAGER_MODE_LIST_DIRECTORY")
    elif len(resets) != 1 or len(calls) != 1 or resets[0].start() > arm.start():
        problems.append("RESET: SCPI_StorageSDListDir must call "
                        "sd_reply_FramingReset() exactly once, keeping its "
                        "generation, before arming the listing (found %d)"
                        % len(calls))
    m = re.search(r"if\s*\(\s*!\s*sd_card_manager_WaitForCompletionPumped\s*\(", body)
    if m is None:
        return problems + ["TIMEOUT: no `!sd_card_manager_WaitForCompletionPumped(` "
                           "branch in SCPI_StorageSDListDir"]
    branch = brace_body(body, m.end())
    rec = RECONCILE_RE.search(branch)
    push = re.search(r"\bSCPI_ErrorPush\s*\(", branch)
    if rec is None:
        problems.append("TIMEOUT: the timeout branch does not call "
                        "SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(gen), "
                        "&context->line_open, &context->unit_output, "
                        "&context->msg_payload)")
    elif push is None or rec.start() > push.start():
        problems.append("TIMEOUT: the reconcile must run before the branch's "
                        "SCPI_ErrorPush()")
    elif len(resets) == 1 and rec.group("gen") != resets[0].group("gen"):
        problems.append("TIMEOUT: sd_reply_FramingClose() must be passed the "
                        "generation the reset returned (%s), not %s"
                        % (resets[0].group("gen"), rec.group("gen")))
    if re.search(r"context\s*->\s*line_open\s*=(?!=)", branch):
        problems.append("TIMEOUT: the timeout branch assigns line_open itself "
                        "(forcing it fabricates an open line, #1115 r2)")
    return problems


def check(app, sd):
    return check_app(app) + check_sd(sd)


def mutate(src, old, new):
    nl = "\r\n" if "\r\n" in src else "\n"
    old = old.replace("\n", nl)
    new = new.replace("\n", nl)
    if src.count(old) != 1:
        raise ValueError("mutant anchor found %d times: %r" % (src.count(old), old[:60]))
    return src.replace(old, new)


MUTANTS = [
    ("app", "publish dropped",
     "            gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk,\n"
     "                                                          bytesWritten);\n", "\n"),
    ("app", "publish from the offered length, not the accepted one",
     "SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk,\n"
     "                                                          bytesWritten)",
     "SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk,\n"
     "                                                          toSend)"),
    ("app", "BUSY never set (audit r1's race)",
     "            gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;\n", "\n"),
    ("app", "a closed listing keeps writing (audit r3)",
     "            if (SdReplyFraming_IsClosed(gSdReplyFramingClosed, gSdReplyFraming)) {",
     "            if (false) {"),
    ("app", "a closed listing stops without aborting the transfer",
     "                sd_card_manager_AbortTransfer();\n                return transferredLength;",
     "                return transferredLength;"),
    ("app", "the expired wait masks BUSY off (audit r4)",
     "    const uint32_t cur = gSdReplyFraming;\n    const uint32_t prev = gSdReplyFramingPrev;\n"
     "    return SdReplyFraming_Unsettled(cur, prev, gen);",
     "    const uint32_t cur = gSdReplyFraming & ~SD_REPLY_FRAMING_BUSY;\n"
     "    const uint32_t prev = gSdReplyFramingPrev;\n"
     "    (void)SdReplyFraming_Settled(cur, prev, gen, &flags);\n    return flags;"),
    ("app", "the reset leaves a stale close (audit r5)",
     "    gSdReplyFramingClosed = 0u;\n", "\n"),
    ("app", "the reader never closes",
     "    gSdReplyFramingClosed = SdReplyFraming_ClosedWord(gen);\n", "\n"),
    ("app", "GETs touch the listing record",
     "    const bool isList = (mode == SD_CARD_MANAGER_MODE_LIST_DIRECTORY);",
     "    const bool isList = true;"),
    ("app", "reader does not wait",
     "        if (SdReplyFraming_Settled(cur, prev, gen, &flags)) {\n            return flags;\n        }\n        vTaskDelay(1);",
     "        (void)SdReplyFraming_Settled(cur, prev, gen, &flags);\n        return flags;"),
    ("app", "reader reads the replaced word first (audit r2 order)",
     "        const uint32_t cur = gSdReplyFraming;\n        const uint32_t prev = gSdReplyFramingPrev;\n",
     "        const uint32_t prev = gSdReplyFramingPrev;\n        const uint32_t cur = gSdReplyFraming;\n"),
    ("app", "reset does not keep the replaced word (audit r2)",
     "    gSdReplyFramingPrev = cur;\n", "\n"),
    ("app", "reset stores the new generation before the replaced word",
     "    gSdReplyFramingPrev = cur;\n    gSdReplyFraming = gen << SD_REPLY_FRAMING_GEN_SHIFT;\n",
     "    gSdReplyFraming = gen << SD_REPLY_FRAMING_GEN_SHIFT;\n    gSdReplyFramingPrev = cur;\n"),
    ("sd", "reset dropped from ListDir",
     "    const uint32_t framingGen = sd_reply_FramingReset();\n",
     "    const uint32_t framingGen = 0u;\n"),
    ("sd", "timeout reads with the wrong generation",
     "sd_reply_FramingClose(framingGen),", "sd_reply_FramingClose(otherGen),"),
    ("sd", "reconcile dropped",
     "SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(framingGen),",
     "(void)(sd_reply_FramingClose(framingGen),"),
    ("sd", "line_open forced on timeout (#1115 r1)",
     "        SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(framingGen),",
     "        context->line_open = TRUE;\n        SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(framingGen),"),
]


def run_mutants(srcs):
    bad = 0
    if check(**srcs):
        print("BAD: the unmutated sources already fail")
        return 1
    for key, label, old, new in MUTANTS:
        m = dict(srcs)
        m[key] = mutate(srcs[key], old, new)
        caught = bool(check(**m))
        print("%s %s" % ("killed  " if caught else "SURVIVED", label))
        bad += 0 if caught else 1
    print("MUTANTS: %d/%d killed" % (len(MUTANTS) - bad, len(MUTANTS)))
    return 1 if bad else 0


APP_OK = """
static volatile uint32_t gSdReplyFraming = 0u;
static volatile uint32_t gSdReplyFramingPrev = 0u;
static volatile uint32_t gSdReplyFramingClosed = 0u;
uint32_t sd_reply_FramingReset(void) {
    const uint32_t cur = gSdReplyFraming;
    const uint32_t gen = SdReplyFraming_NextGen(cur);
    gSdReplyFramingClosed = 0u;
    gSdReplyFramingPrev = cur;
    gSdReplyFraming = gen << SD_REPLY_FRAMING_GEN_SHIFT;
    return gen;
}
uint32_t sd_reply_FramingClose(uint32_t gen) {
    gSdReplyFramingClosed = SdReplyFraming_ClosedWord(gen);
    uint32_t flags = 0u;
    for (uint32_t i = 0u; i < N; i++) {
        const uint32_t cur = gSdReplyFraming;
        const uint32_t prev = gSdReplyFramingPrev;
        if (SdReplyFraming_Settled(cur, prev, gen, &flags)) {
            return flags;
        }
        vTaskDelay(1);
    }
    const uint32_t cur = gSdReplyFraming;
    const uint32_t prev = gSdReplyFramingPrev;
    return SdReplyFraming_Unsettled(cur, prev, gen);
}
size_t sd_card_manager_DataReadyCB(sd_card_manager_mode_t mode, uint8_t *p, size_t n) {
    const bool isList = (mode == SD_CARD_MANAGER_MODE_LIST_DIRECTORY);
    while (x) {
        if (isList) {
            gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;
            if (SdReplyFraming_IsClosed(gSdReplyFramingClosed, gSdReplyFraming)) {
                gSdReplyFraming = gSdReplyFraming & ~SD_REPLY_FRAMING_BUSY;
                sd_card_manager_AbortTransfer();
                return transferredLength;
            }
        }
        if (toTcp) {
            bytesWritten = sd_reply_write_tcp(g, chunk, toSend);
        } else {
            bytesWritten = sd_reply_write_usb(chunk, toSend);
        }
        if (isList) {
            gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk, bytesWritten);
        }
        if (bytesWritten > 0) {
            transferredLength += bytesWritten;
        }
    }
}
"""
SD_OK = """
scpi_result_t SCPI_StorageSDListDir(scpi_t * context){
    context->interface->write(context, "", 0);
    const uint32_t framingGen = sd_reply_FramingReset();
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_LIST_DIRECTORY;
    if (!sd_card_manager_WaitForCompletionPumped(SCPI_SD_LIST_TIMEOUT_MS)) {
        SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(framingGen), &context->line_open,
                                        &context->unit_output, &context->msg_payload);
        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);
    }
    context->line_open = TRUE;
}
"""


def self_test():
    cases = [
        ("both fixtures pass", APP_OK, SD_OK, False),
        ("publish in a comment only",
         APP_OK.replace("        gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk, bytesWritten);",
                        "        /* gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk, bytesWritten); */"),
         SD_OK, True),
        ("publish only inside the accepted branch (BUSY left set on a refusal)",
         APP_OK.replace("        gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk, bytesWritten);\n", "")
               .replace("            transferredLength += bytesWritten;",
                        "            gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk, bytesWritten);\n"
                        "            transferredLength += bytesWritten;"),
         SD_OK, True),
        ("BUSY set after the write",
         APP_OK.replace("        gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;\n", "")
               .replace("        gSdReplyFraming = SdReplyFraming_AfterAttempt(",
                        "        gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;\n"
                        "        gSdReplyFraming = SdReplyFraming_AfterAttempt("),
         SD_OK, True),
        ("reader returns without waiting",
         APP_OK.replace("        vTaskDelay(1);\n", ""), SD_OK, True),
        ("closed check after the write",
         APP_OK.replace("            if (SdReplyFraming_IsClosed(gSdReplyFramingClosed, gSdReplyFraming)) {\n"
                        "                gSdReplyFraming = gSdReplyFraming & ~SD_REPLY_FRAMING_BUSY;\n"
                        "                sd_card_manager_AbortTransfer();\n"
                        "                return transferredLength;\n"
                        "            }\n", "")
               .replace("        if (isList) {\n            gSdReplyFraming = SdReplyFraming_AfterAttempt(",
                        "        if (SdReplyFraming_IsClosed(gSdReplyFramingClosed, gSdReplyFraming)) {\n"
                        "            gSdReplyFraming = gSdReplyFraming & ~SD_REPLY_FRAMING_BUSY;\n"
                        "            sd_card_manager_AbortTransfer();\n"
                        "            return transferredLength;\n"
                        "        }\n"
                        "        if (isList) {\n            gSdReplyFraming = SdReplyFraming_AfterAttempt("),
         SD_OK, True),
        ("closed listing leaves BUSY set",
         APP_OK.replace("                gSdReplyFraming = gSdReplyFraming & ~SD_REPLY_FRAMING_BUSY;\n", ""),
         SD_OK, True),
        ("listing record kept for every mode",
         APP_OK.replace("        if (isList) {\n            gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;",
                        "        {\n            gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;"),
         SD_OK, True),
        ("reader closes after waiting",
         APP_OK.replace("    gSdReplyFramingClosed = SdReplyFraming_ClosedWord(gen);\n", "")
               .replace("    return SdReplyFraming_Unsettled(cur, prev, gen);\n}",
                        "    gSdReplyFramingClosed = SdReplyFraming_ClosedWord(gen);\n"
                        "    return SdReplyFraming_Unsettled(cur, prev, gen);\n}"),
         SD_OK, True),
        ("expired wait returns the masked flags",
         APP_OK.replace("    return SdReplyFraming_Unsettled(cur, prev, gen);\n}",
                        "    return (cur & ~SD_REPLY_FRAMING_BUSY);\n}"),
         SD_OK, True),
        ("expired wait reads prev first",
         APP_OK.replace("    const uint32_t cur = gSdReplyFraming;\n    const uint32_t prev = gSdReplyFramingPrev;\n"
                        "    return SdReplyFraming_Unsettled",
                        "    const uint32_t prev = gSdReplyFramingPrev;\n    const uint32_t cur = gSdReplyFraming;\n"
                        "    return SdReplyFraming_Unsettled"),
         SD_OK, True),
        ("a second closed-word writer",
         APP_OK.replace("        if (bytesWritten > 0) {\n",
                        "        gSdReplyFramingClosed = 0u;\n        if (bytesWritten > 0) {\n"),
         SD_OK, True),
        ("reset keeps a stale close",
         APP_OK.replace("    gSdReplyFramingClosed = 0u;\n", ""), SD_OK, True),
        ("reset clears the close after the new generation",
         APP_OK.replace("    gSdReplyFramingClosed = 0u;\n", "")
               .replace("    return gen;\n", "    gSdReplyFramingClosed = 0u;\n    return gen;\n"),
         SD_OK, True),
        ("a second writer", APP_OK.replace("transferredLength += bytesWritten;",
                                           "transferredLength += bytesWritten; gSdReplyFraming = 3u;"),
         SD_OK, True),
        ("reset after the arm", APP_OK,
         SD_OK.replace("    const uint32_t framingGen = sd_reply_FramingReset();\n", "")
              .replace("_LIST_DIRECTORY;\n",
                       "_LIST_DIRECTORY;\n    const uint32_t framingGen = sd_reply_FramingReset();\n"),
         True),
        ("reset result discarded", APP_OK,
         SD_OK.replace("    const uint32_t framingGen = sd_reply_FramingReset();\n",
                       "    sd_reply_FramingReset();\n"),
         True),
        ("timeout passes a literal generation", APP_OK,
         SD_OK.replace("sd_reply_FramingClose(framingGen)", "sd_reply_FramingClose(0u)"), True),
        ("reset keeps no replaced word",
         APP_OK.replace("    gSdReplyFramingPrev = cur;\n", ""), SD_OK, True),
        ("reset keeps the word after the new generation",
         APP_OK.replace("    gSdReplyFramingPrev = cur;\n", "")
               .replace("    return gen;\n", "    gSdReplyFramingPrev = cur;\n    return gen;\n"),
         SD_OK, True),
        ("reader reads prev first",
         APP_OK.replace("        const uint32_t cur = gSdReplyFraming;\n        const uint32_t prev = gSdReplyFramingPrev;\n",
                        "        const uint32_t prev = gSdReplyFramingPrev;\n        const uint32_t cur = gSdReplyFraming;\n"),
         SD_OK, True),
        ("reconcile after the push", APP_OK,
         SD_OK.replace("        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n", "")
              .replace("    if (!sd_card_manager_WaitForCompletionPumped(SCPI_SD_LIST_TIMEOUT_MS)) {\n",
                       "    if (!sd_card_manager_WaitForCompletionPumped(SCPI_SD_LIST_TIMEOUT_MS)) {\n"
                       "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n"),
         True),
        ("reconcile in a string only", APP_OK,
         SD_OK.replace("        SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(framingGen), &context->line_open,\n"
                       "                                        &context->unit_output, &context->msg_payload);\n",
                       '        LOG_E("SdReplyFraming_ReconcileTimeout(sd_reply_FramingClose(framingGen), &context->line_open, '
                       '&context->unit_output, &context->msg_payload)");\n'),
         True),
        ("timeout forces line_open", APP_OK,
         SD_OK.replace("        SCPI_ErrorPush(", "        context->line_open = TRUE;\n        SCPI_ErrorPush("),
         True),
        ("the pre-#1399 shape (nothing wired)",
         "size_t sd_card_manager_DataReadyCB(int m, uint8_t *p, size_t n) {\n"
         "    if (bytesWritten > 0) { transferredLength += bytesWritten; }\n}\n",
         "scpi_result_t SCPI_StorageSDListDir(scpi_t * context){\n"
         "    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_LIST_DIRECTORY;\n"
         "    if (!sd_card_manager_WaitForCompletionPumped(T)) {\n"
         "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n    }\n}\n",
         True),
    ]
    ok = True
    for label, app, sd, want_fail in cases:
        failed = bool(check(app, sd))
        good = failed == want_fail
        ok = ok and good
        print("%s %s" % ("ok  " if good else "BAD ", label))
    print("SELF-TEST " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--app", help="firmware/src/app_freertos.c")
    ap.add_argument("--sd", help="firmware/src/services/SCPI/SCPIStorageSD.c")
    ap.add_argument("--mutants", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    if not (a.app and a.sd):
        ap.error("--app and --sd are required")
    srcs = {}
    for key, path in (("app", a.app), ("sd", a.sd)):
        with open(path, encoding="utf-8", newline="") as f:
            srcs[key] = f.read()
    if a.mutants:
        return run_mutants(srcs)
    problems = check(**srcs)
    for p in problems:
        print("FAIL: %s" % p)
    print("RESULT: %d problem(s)" % len(problems))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
