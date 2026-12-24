#!/usr/bin/env python3
"""fw#1265 round 4: run test_1265_microrl_line_done.c against the REAL microrl.c,
then against each MUTANT of it, and require the NAMED case to go red.

  python3 check_1265_microrl.py               # baseline + mutants
  python3 check_1265_microrl.py --out BIN     # also publish the passing binary
  python3 check_1265_microrl.py --microrl-src PATH --baseline-only
        # the same cases against another microrl.c (for example the round-3
        # head's, which has no line_done hook, to watch them go red)

A mutant whose text is not found exactly once is REFUSED (exit 2), never a pass.
It also pins the WIRING the library cannot see: that each transport registers a
line-done callback and that the callback releases the pending GET on THAT
transport's own SCPI context (a swapped context would start, or fail to start,
the wrong transport's transfer). That check is textual over the two real
functions, extracted with the repo's brace-balanced extractor, and is itself
proven by mutants.

Exit 0 = baseline green and every mutant killed; 1 = red baseline or survivor;
2 = could not build or apply something.
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hash_function as hf          # noqa: E402

FW = os.path.join(HERE, "..", "..", "firmware", "src")
USB_SRC = os.path.join(FW, "services", "UsbCdc", "UsbCdc.c")
TCP_SRC = os.path.join(FW, "services", "wifi_services", "wifi_tcp_server.c")
LIB = os.path.join(HERE, "..", "..", "firmware", "src", "libraries", "microrl", "src")
TEST = os.path.join(HERE, "test_1265_microrl_line_done.c")

CALL = "pThis->line_done(pThis);"
GUARD = "if (pThis->line_done != NULL)"
CLEAR = "    // Start the next line\n    microrl_clear(pThis);\n"

# (name, [(old, new), ...], case that must go red). Each `old` must occur once.
HIST_CLEAR = "\tpThis->ring_hist.end = 0;\n"
MUTANTS = (
    ("clear_history_keeps_the_ring",     # the clear does nothing at all
     [("\tmemset(pThis->ring_hist.ring_buf, 0, _RING_HISTORY_LEN);\n"
       "\tpThis->ring_hist.begin = 0;\n" + HIST_CLEAR +
       "\tpThis->ring_hist.cur = 0;\n", "")],
     "a_cleared_history_recalls_nothing"),
    ("clear_history_moves_the_terminal",
     [(HIST_CLEAR, HIST_CLEAR + "\tpThis->terminalPos = 0;\n")],
     "clearing_the_history_leaves_the_echo_byte_identical"),
    ("line_done_never_called",
     [(CALL, "(void) 0;")],
     "line_done_runs_after_execute_and_after_the_prompt_usb_console"),
    ("line_done_called_twice",
     [(CALL, CALL + " " + CALL)],
     "line_done_runs_exactly_once_per_line"),
    ("line_done_before_the_prompt",
     [(CALL, "(void) 0;"),
      (CLEAR, "    if (pThis->line_done != NULL) { pThis->line_done(pThis); }\n"
              "    // Start the next line\n    microrl_clear(pThis);\n")],
     "line_done_runs_after_execute_and_after_the_prompt_usb_console"),
    ("line_done_before_execute",
     [(CALL, "(void) 0;"),
      ("\t\tpThis->execute (pThis, pThis->cmdlen, pThis->cmdline);",
       "if (pThis->line_done != NULL) { pThis->line_done(pThis); }\n"
       "\t\tpThis->execute (pThis, pThis->cmdlen, pThis->cmdline);")],
     "line_done_runs_after_execute_and_after_the_prompt_tcp_console"),
    ("line_done_only_when_echo_is_on",
     [(GUARD, "if (pThis->line_done != NULL && pThis->echoOn > -1)")],
     "line_done_still_runs_when_echo_is_off_and_the_prompt_is_not_printed"),
    ("line_done_only_when_echo_is_positive",
     [(GUARD, "if (pThis->line_done != NULL && pThis->echoOn > 0)")],
     "line_done_runs_after_execute_and_after_the_prompt_tcp_console"),
    ("line_done_not_cleared_by_init",
     [("\tpThis->line_done = NULL;  // DAQiFi (fw#1265)\n", "")],
     "a_console_with_no_line_done_callback_behaves_as_before"),
    ("line_done_fires_on_partial_input",
     [(CALL, "(void) 0;"),
      ("void microrl_insert_char (microrl_t * pThis, int ch)\n{\n",
       "void microrl_insert_char (microrl_t * pThis, int ch)\n{\n"
       "\tif (pThis->line_done != NULL && ch == '?') { pThis->line_done(pThis); }\n")],
     "no_line_done_before_the_line_is_complete"),
    ("backspace_copies_from_the_line_end",
     [("pThis->cmdline + pThis->dataCursor + 1,", "pThis->cmdline + pThis->cmdlen,")],
     "backspace_in_the_middle_of_a_line_keeps_the_rest"),
)


class Refused(Exception):
    pass


# (source key, init function, release function, the exact release call, the exact
# registration call). The release call names the transport's OWN scpi context.
WIRING = (
    ("usb", "UsbCdc_Initialize", "microrl_lineDone",
     "SCPI_StorageSDGetLineEnd(&gRunTimeUsbSttings.scpiContext);",
     "microrl_set_line_done_callback(\n            &gRunTimeUsbSttings.console,\n            microrl_lineDone);",
     "microrl_t* context"),
    # #1073: the TCP console is (re)initialised by ConsoleInit, which
    # wifi_tcp_server_Initialize calls (checked in wiring_problems): microrl_init
    # clears the callbacks, so the reset of a closed client's partial line must
    # register them again.
    ("tcp", "ConsoleInit", "microrl_lineDone",
     "SCPI_StorageSDGetLineEnd(&client->scpiContext);",
     "microrl_set_line_done_callback(&gpServerData->client.console, microrl_lineDone);",
     "microrl_t* context"),
)


def _norm(s):
    return s.replace("\r\n", "\n")


def _body_of(text, header):
    """The braces-balanced body that follows `header` (found exactly once). The
    release function is also named as an ARGUMENT in the registration call, which
    hash_function.extract refuses to read past, so it is located by its definition
    line instead; its body here is two statements with no braces in strings."""
    if text.count(header) != 1:
        return None
    i = text.index(header) + len(header)
    depth, j = 1, i
    while j < len(text) and depth:
        depth += {"{": 1, "}": -1}.get(text[j], 0)
        j += 1
    return text[i:j] if depth == 0 else None


def wiring_problems(texts):
    """-> list of problems; empty = both transports wired to their own context."""
    problems = []
    for key, init_fn, rel_fn, call, reg, ctx_decl in WIRING:
        text = _norm(texts[key])
        init = hf.extract(text, "x %s(" % init_fn)
        rel = _body_of(text, "static void %s(%s) {" % (rel_fn, ctx_decl))
        if init is None or rel is None:
            problems.append("%s: cannot find %s / %s" % (key, init_fn, rel_fn))
            continue
        if _norm(call) not in rel:
            problems.append("%s: %s does not release on its own context (%s)" %
                            (key, rel_fn, call))
        if init.count(_norm(reg)) != 1:
            problems.append("%s: %s does not register %s exactly once" %
                            (key, init_fn, rel_fn))
    tcp_init = hf.extract(_norm(texts["tcp"]), "x wifi_tcp_server_Initialize(")
    if tcp_init is None or tcp_init.count("ConsoleInit();") != 1:
        problems.append("tcp: wifi_tcp_server_Initialize does not call "
                        "ConsoleInit() exactly once")
    return problems


def read_text(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        return fh.read()


def check_wiring():
    texts = {"usb": read_text(USB_SRC), "tcp": read_text(TCP_SRC)}
    problems = wiring_problems(texts)
    if problems:
        print("WIRING FAILED:\n  " + "\n  ".join(problems))
        return 1
    print("wiring: both transports register microrl_lineDone and release on their own context")
    # mutants of the wiring text: each must make wiring_problems complain
    mutants = (
        ("usb_release_uses_the_tcp_context", "usb",
         "SCPI_StorageSDGetLineEnd(&gRunTimeUsbSttings.scpiContext);",
         "SCPI_StorageSDGetLineEnd(NULL);"),
        ("usb_registration_removed", "usb",
         "microrl_set_line_done_callback(\n            &gRunTimeUsbSttings.console,\n            microrl_lineDone);",
         "(void) 0;"),
        ("tcp_release_uses_a_wrong_context", "tcp",
         "SCPI_StorageSDGetLineEnd(&client->scpiContext);",
         "SCPI_StorageSDGetLineEnd(NULL);"),
        ("tcp_registration_removed", "tcp",
         "microrl_set_line_done_callback(&gpServerData->client.console, microrl_lineDone);",
         "(void) 0;"),
        ("tcp_initialize_skips_console_init", "tcp",
         # anchored on the loop above it: Initialize's call, not the
         # per-connection reset in ProcessReceivedBuff (#1411)
         "        }\n        ConsoleInit();\n", "        }\n        (void) 0;\n"),
        ("tcp_registered_twice", "tcp",
         "microrl_set_line_done_callback(&gpServerData->client.console, microrl_lineDone);",
         "microrl_set_line_done_callback(&gpServerData->client.console, microrl_lineDone);\n"
         "        microrl_set_line_done_callback(&gpServerData->client.console, microrl_lineDone);"),
    )
    bad = []
    for name, key, old, new in mutants:
        src = _norm(texts[key])
        o = _norm(old)
        if src.count(o) != 1:
            raise Refused("wiring mutant %s: text found %d times, need 1" %
                          (name, src.count(o)))
        mutated = dict(texts)
        mutated[key] = src.replace(o, _norm(new))
        killed = bool(wiring_problems(mutated))
        print("  wiring mutant %-36s -> %s" % (name, "killed" if killed else "SURVIVED"))
        if not killed:
            bad.append(name)
    if bad:
        print("SURVIVING WIRING MUTANTS: %s" % bad)
        return 1
    return 0


def compile_run(workdir, tag, microrl_c):
    exe = os.path.join(workdir, "t1265m_%s" % tag)
    cc = os.environ.get("CC", "gcc")
    cmd = [cc, "-std=gnu11", "-O0", "-g", "-Werror=unused-function",
           "-I", HERE, "-I", LIB, "-o", exe, TEST, microrl_c]
    if tag != "base":
        cmd.insert(1, "-w")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=30)
    return rp.returncode, rp.stdout, exe


def main(argv):
    src = os.path.join(LIB, "microrl.c")
    if "--microrl-src" in argv:
        src = os.path.abspath(argv[argv.index("--microrl-src") + 1])
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    with open(src, "r", encoding="utf-8", errors="strict") as fh:
        text = fh.read()          # text mode: CRLF checkouts read as LF
    with tempfile.TemporaryDirectory(prefix="t1265m_") as wd:
        base_c = os.path.join(wd, "microrl_base.c")
        with open(base_c, "w", encoding="utf-8", newline="") as fh:
            fh.write(text)
        rc, out, base_exe = compile_run(wd, "base", base_c)
        sys.stdout.write(out if rc != 0 else "")
        print("baseline: %s" % (out.strip().splitlines() or ["(no output)"])[-1])
        if rc != 0:
            print("BASELINE FAILED")
            return 1
        if "--baseline-only" in argv:
            return 0
        if check_wiring() != 0:
            return 1
        survived = []
        for name, edits, case in MUTANTS:
            mutated = text
            for old, new in edits:
                if mutated.count(old) != 1:
                    raise Refused("mutant %s: text found %d times, need 1: %r" %
                                  (name, mutated.count(old), old[:50]))
                mutated = mutated.replace(old, new)
            mc = os.path.join(wd, "microrl_m.c")
            with open(mc, "w", encoding="utf-8", newline="") as fh:
                fh.write(mutated)
            rc, out, _ = compile_run(wd, "m", mc)
            red = ("[FAIL] %s" % case) in out
            killed = (rc != 0) and red
            print("  mutant %-38s -> %s%s" % (
                name, "killed" if killed else "SURVIVED",
                " (%s)" % case if killed else ""))
            if not killed:
                survived.append(name)
        if survived:
            print("SURVIVING MUTANTS: %s" % survived)
            return 1
        if out_exe:
            stage = out_exe + ".tmp%d" % os.getpid()
            try:
                shutil.copyfile(base_exe, stage)
                shutil.copymode(base_exe, stage)
                os.replace(stage, out_exe)
            finally:
                if os.path.lexists(stage):
                    os.remove(stage)
    print("OK: %d mutants, all killed" % len(MUTANTS))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
