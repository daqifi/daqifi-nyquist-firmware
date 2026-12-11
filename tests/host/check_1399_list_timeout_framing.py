#!/usr/bin/env python3
"""#1399: the SD:LISt? timeout frames its error against the bytes that reached
the wire -- pin the production WIRING of Util/SdReplyFraming.h.

test_1003_1010_compound_error_line.c compiles the helper itself and proves
what it does with a stalled listing. It cannot prove the device CALLS it.
This checker pins the three places that make the helper load-bearing:

  RECORD   sd_card_manager_DataReadyCB() (app_freertos.c) sets BUSY in the
           word before its transport write and, after the write and before it
           acts on the result, publishes SdReplyFraming_AfterAttempt(
           gSdReplyFraming, chunk, bytesWritten) -- the accepted prefix, BUSY
           cleared in the same store (audit r1: a word published later than
           the ring write can be read stale by the higher-priority USB task).
           Those two, the declaration and sd_reply_FramingReset() are the only
           writes of gSdReplyFraming.
  SETTLE   sd_reply_Framing() waits while BUSY is set (bounded, vTaskDelay)
           before it returns the word.
  RESET    SCPI_StorageSDListDir() (SCPIStorageSD.c) calls
           sd_reply_FramingReset() before it arms the listing (the
           `mode = SD_CARD_MANAGER_MODE_LIST_DIRECTORY` write), so a previous
           reply's word cannot frame this one.
  TIMEOUT  the `!sd_card_manager_WaitForCompletionPumped(...)` branch calls
           SdReplyFraming_ReconcileTimeout(sd_reply_Framing(),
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
RECONCILE_RE = re.compile(
    r"SdReplyFraming_ReconcileTimeout" + WS + r"\(" + WS
    + r"sd_reply_Framing" + WS + r"\(" + WS + r"\)" + WS + r"," + WS
    + r"&" + WS + r"context" + WS + r"->" + WS + r"line_open" + WS + r"," + WS
    + r"&" + WS + r"context" + WS + r"->" + WS + r"unit_output" + WS + r"," + WS
    + r"&" + WS + r"context" + WS + r"->" + WS + r"msg_payload" + WS + r"\)")


def check_app(src):
    problems = []
    code = strip_comments(src)
    writes = [m.start() for m in re.finditer(r"\bgSdReplyFraming\s*=(?!=)", code)]
    try:
        cb = function_body(code, r"^size_t\s+sd_card_manager_DataReadyCB\s*\(")
        reset = function_body(code, r"^void\s+sd_reply_FramingReset\s*\(")
        getter = function_body(code, r"^uint32_t\s+sd_reply_Framing\s*\(")
    except ValueError as e:
        return ["RECORD: %s" % e]
    calls = [m.start() for m in re.finditer(r"\bsd_reply_write_(?:usb|tcp)\s*\(", cb)]
    busy = BUSY_RE.search(cb)
    rec = RECORD_RE.search(cb)
    acted = re.search(r"if\s*\(\s*bytesWritten\s*>\s*0u?\s*\)", cb)
    if len(calls) != 2:
        problems.append("RECORD: DataReadyCB should make 2 transport write calls, "
                        "found %d" % len(calls))
    elif busy is None or busy.start() > min(calls):
        problems.append("RECORD: DataReadyCB does not set SD_REPLY_FRAMING_BUSY in "
                        "gSdReplyFraming before its transport write")
    elif rec is None:
        problems.append("RECORD: DataReadyCB does not publish gSdReplyFraming = "
                        "SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk, "
                        "bytesWritten)")
    elif rec.start() < max(calls) or acted is None or rec.start() > acted.start():
        problems.append("RECORD: the publish must follow both write calls and "
                        "precede `if (bytesWritten > 0)` (unconditional, so BUSY "
                        "is always cleared)")
    if re.search(r"\bgSdReplyFraming\s*=\s*0u?\s*;", reset) is None:
        problems.append("RESET: sd_reply_FramingReset() does not clear "
                        "gSdReplyFraming to 0")
    loop = re.search(r"\bfor\s*\(", getter)
    if (loop is None
            or re.search(r"SD_REPLY_FRAMING_BUSY", brace_body(getter, loop.end())) is None
            or re.search(r"\bvTaskDelay\s*\(", brace_body(getter, loop.end())) is None):
        problems.append("SETTLE: sd_reply_Framing() does not wait (a bounded loop "
                        "with vTaskDelay) while SD_REPLY_FRAMING_BUSY is set")
    # Writers: the declaration's initialiser, the reset, BUSY, the publish.
    decl = re.search(r"static\s+volatile\s+uint32_t\s+gSdReplyFraming\s*=", code)
    allowed = 1 + 2 + (1 if decl else 0)
    if len(writes) != allowed:
        problems.append("RECORD: gSdReplyFraming has %d writes, want %d (the "
                        "declaration, the reset, BUSY, the publish)"
                        % (len(writes), allowed))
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
    resets = [m.start() for m in re.finditer(r"\bsd_reply_FramingReset\s*\(\s*\)", body)]
    if arm is None:
        problems.append("RESET: SCPI_StorageSDListDir no longer arms "
                        "SD_CARD_MANAGER_MODE_LIST_DIRECTORY")
    elif len(resets) != 1 or resets[0] > arm.start():
        problems.append("RESET: SCPI_StorageSDListDir must call "
                        "sd_reply_FramingReset() exactly once, before arming "
                        "the listing (found %d)" % len(resets))
    m = re.search(r"if\s*\(\s*!\s*sd_card_manager_WaitForCompletionPumped\s*\(", body)
    if m is None:
        return problems + ["TIMEOUT: no `!sd_card_manager_WaitForCompletionPumped(` "
                           "branch in SCPI_StorageSDListDir"]
    branch = brace_body(body, m.end())
    rec = RECONCILE_RE.search(branch)
    push = re.search(r"\bSCPI_ErrorPush\s*\(", branch)
    if rec is None:
        problems.append("TIMEOUT: the timeout branch does not call "
                        "SdReplyFraming_ReconcileTimeout(sd_reply_Framing(), "
                        "&context->line_open, &context->unit_output, "
                        "&context->msg_payload)")
    elif push is None or rec.start() > push.start():
        problems.append("TIMEOUT: the reconcile must run before the branch's "
                        "SCPI_ErrorPush()")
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
     "        gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk,\n"
     "                                                      bytesWritten);\n", "\n"),
    ("app", "publish from the offered length, not the accepted one",
     "SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk,\n"
     "                                                      bytesWritten)",
     "SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk,\n"
     "                                                      toSend)"),
    ("app", "BUSY never set (audit r1's race)",
     "        gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;\n", "\n"),
    ("app", "reader does not wait out BUSY",
     "        if ((w & SD_REPLY_FRAMING_BUSY) == 0u) {\n            return w;\n        }\n        vTaskDelay(1);",
     "        return w;"),
    ("app", "reset does nothing",
     "void sd_reply_FramingReset(void) {\n    gSdReplyFraming = 0u;",
     "void sd_reply_FramingReset(void) {\n    (void)0;"),
    ("sd", "reset dropped from ListDir",
     "    sd_reply_FramingReset();\n", "\n"),
    ("sd", "reconcile dropped",
     "SdReplyFraming_ReconcileTimeout(sd_reply_Framing(),",
     "(void)(sd_reply_Framing(),"),
    ("sd", "line_open forced on timeout (#1115 r1)",
     "        SdReplyFraming_ReconcileTimeout(sd_reply_Framing(),",
     "        context->line_open = TRUE;\n        SdReplyFraming_ReconcileTimeout(sd_reply_Framing(),"),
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
void sd_reply_FramingReset(void) {
    gSdReplyFraming = 0u;
}
uint32_t sd_reply_Framing(void) {
    for (uint32_t i = 0u; i < N; i++) {
        const uint32_t w = gSdReplyFraming;
        if ((w & SD_REPLY_FRAMING_BUSY) == 0u) {
            return w;
        }
        vTaskDelay(1);
    }
    return gSdReplyFraming & ~SD_REPLY_FRAMING_BUSY;
}
size_t sd_card_manager_DataReadyCB(sd_card_manager_mode_t mode, uint8_t *p, size_t n) {
    while (x) {
        gSdReplyFraming = gSdReplyFraming | SD_REPLY_FRAMING_BUSY;
        if (toTcp) {
            bytesWritten = sd_reply_write_tcp(g, chunk, toSend);
        } else {
            bytesWritten = sd_reply_write_usb(chunk, toSend);
        }
        gSdReplyFraming = SdReplyFraming_AfterAttempt(gSdReplyFraming, chunk, bytesWritten);
        if (bytesWritten > 0) {
            transferredLength += bytesWritten;
        }
    }
}
"""
SD_OK = """
scpi_result_t SCPI_StorageSDListDir(scpi_t * context){
    context->interface->write(context, "", 0);
    sd_reply_FramingReset();
    pSDCardRuntimeConfig->mode = SD_CARD_MANAGER_MODE_LIST_DIRECTORY;
    if (!sd_card_manager_WaitForCompletionPumped(SCPI_SD_LIST_TIMEOUT_MS)) {
        SdReplyFraming_ReconcileTimeout(sd_reply_Framing(), &context->line_open,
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
        ("a second writer", APP_OK.replace("transferredLength += bytesWritten;",
                                           "transferredLength += bytesWritten; gSdReplyFraming = 3u;"),
         SD_OK, True),
        ("reset after the arm", APP_OK,
         SD_OK.replace("    sd_reply_FramingReset();\n", "")
              .replace("_LIST_DIRECTORY;\n", "_LIST_DIRECTORY;\n    sd_reply_FramingReset();\n"),
         True),
        ("reconcile after the push", APP_OK,
         SD_OK.replace("        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n", "")
              .replace("    if (!sd_card_manager_WaitForCompletionPumped(SCPI_SD_LIST_TIMEOUT_MS)) {\n",
                       "    if (!sd_card_manager_WaitForCompletionPumped(SCPI_SD_LIST_TIMEOUT_MS)) {\n"
                       "        SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n"),
         True),
        ("reconcile in a string only", APP_OK,
         SD_OK.replace("        SdReplyFraming_ReconcileTimeout(sd_reply_Framing(), &context->line_open,\n"
                       "                                        &context->unit_output, &context->msg_payload);\n",
                       '        LOG_E("SdReplyFraming_ReconcileTimeout(sd_reply_Framing(), &context->line_open, '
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
