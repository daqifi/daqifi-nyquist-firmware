#!/usr/bin/env python3
"""fw#1265 round 2: run the REAL SCPI_StorageSDGetData behind the REAL libscpi.

Extracts the handler VERBATIM from SCPIStorageSD.c (the same extractor and
definition rule as check_1265_sd_get_handler.py), splices it into
`test_1265_sd_get_parse.scaffold.c`, links it against the vendored libscpi
sources (the same list and defines the #999 host test uses), feeds LITERAL
command lines through SCPI_Input -> SCPI_Parse and RUNS it; then does the same
for each MUTANT of the handler text and requires the NAMED case to go red.

  python3 check_1265_sd_get_parse.py                    # baseline + mutants
  python3 check_1265_sd_get_parse.py --out BIN          # publish the binary
  python3 check_1265_sd_get_parse.py --sd-src PATH --baseline-only
        # the same cases against another revision of the handler (for example
        # the round-1 head 62d4e61f, to watch them go red)

Exit 0 = baseline green and every mutant killed; 1 = red baseline or survivor;
2 = could not build or apply something (never a pass).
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
SD_SRC = os.path.join(FW, "services", "SCPI", "SCPIStorageSD.c")
SCAFFOLD = os.path.join(HERE, "test_1265_sd_get_parse.scaffold.c")
LIBSCPI = os.path.join(FW, "libraries", "scpi", "libscpi")
LIBSCPI_SRCS = [os.path.join(LIBSCPI, "src", n) for n in (
    "error.c", "fifo.c", "ieee488.c", "minimal.c", "parser.c", "units.c",
    "utils.c", "lexer.c", "expression.c")]
# #1375: utils.c renders doubles through Util/DoubleFmt.h, whose digits come
# from the vendored Ryu printer, built by Util/DoubleFmtRyu.c (which needs
# Ryu's root on the include path). Same unit the Makefile's LIBSCPI_SRCS adds.
RYU_DIR = os.path.join(FW, "third_party", "ryu")
LIBSCPI_SRCS.append(os.path.join(FW, "Util", "DoubleFmtRyu.c"))
# #1353: parser.c calls SCPI_DispatchEnter/Exit around every callback; this
# harness links the real parser.c without SCPIInterface.c, so it links the
# pass-through (pre-#1353 dispatch, not a test of the gate).
DISPATCH_STUB = os.path.join(HERE, "stubs", "scpi_dispatch_passthrough.c")
FUNC = "SCPI_StorageSDGetData"
FUNC_LINE_END = "SCPI_StorageSDGetLineEnd"
# A revision with no end-of-line release (origin/main, or the round-3 head
# 19b8a965): the scaffold still has to compile so the round-4 cases RUN and go
# red. A transport with no release step does nothing at the end of a line.
LINE_END_FALLBACK = ("static void %s(scpi_t *context) { (void) context; }\n"
                     % FUNC_LINE_END)

GUARD = "if (context->parser_state.numberOfParameters < 0) {"
GUARD_BODY = ("SCPI_ErrorPush(context, SCPI_ERROR_INVALID_STRING_DATA);\n"
              "            result = SCPI_RES_ERR;\n"
              "            goto __exit_point;")

# (name, old text, new text, case that must go red). Each `old` must occur
# exactly once in the handler.
MUTANTS = (
    ("guard_removed",
     GUARD, "if (0) {",
     "trailing_comma_after_the_tag_is_refused_not_downgraded_to_the_default_file"),
    ("guard_reads_the_wrong_field",
     GUARD, "if (context->parser_state.programData.len < 0) {",
     "trailing_comma_after_the_filename_is_refused"),
    ("guard_pushes_but_does_not_exit",
     GUARD_BODY, "SCPI_ErrorPush(context, SCPI_ERROR_INVALID_STRING_DATA);",
     "trailing_comma_after_the_filename_is_refused"),
    ("guard_exemption_for_an_empty_remainder_removed",
     "(*rest != '\\0' && *rest != '\\r' && *rest != '\\n' && *rest != ';')",
     "1",
     "a_header_followed_by_only_whitespace_still_reads_the_default_file"),
    ("guard_exempts_a_remainder_that_has_text",
     "(*rest != '\\0' && *rest != '\\r' && *rest != '\\n' && *rest != ';')",
     "(*rest == 'Z')",
     "trailing_comma_after_the_filename_is_refused"),
    ("guard_wrong_code",
     "SCPI_ErrorPush(context, SCPI_ERROR_INVALID_STRING_DATA);",
     "SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);",
     "a_malformed_line_is_refused_with_a_bare_newline_too"),
    ("guard_exits_silently",
     "SCPI_ErrorPush(context, SCPI_ERROR_INVALID_STRING_DATA);",
     "(void) 0;",
     "trailing_comma_after_the_tag_is_refused_not_downgraded_to_the_default_file"),
    ("tag_validity_not_written",
     "pSDCardRuntimeConfig->opGetTagValid = haveTag;",
     "(void) 0;",
     "a_well_formed_untagged_line_stays_untagged"),
    ("third_parameter_not_checked",
     "if (SCPI_Parameter(context, &extraTok, FALSE)) {",
     "if (0) {",
     "a_third_parameter_is_still_refused_with_minus_108"),
    # ---- round 4: compound lines through the real parser ----------------------
    ("tagged_handler_arms_at_once",
     "    if (haveTag) {\n        /* fw#1265 round 4: DO NOT arm yet.",
     "    if (0) {\n        /* fw#1265 round 4: DO NOT arm yet.",
     "a_tagged_get_in_the_middle_of_a_line_starts_only_after_the_prompt"),
    ("line_end_never_arms",
     "if (!SD_ArmOrRefuse(context, \"GET\", pSDCardRuntimeConfig)) {\n        /* fw#1265 r4: refused",
     "if (0) {\n        /* fw#1265 r4: refused",
     "a_tagged_get_in_the_middle_of_a_line_starts_only_after_the_prompt"),
    ("line_end_ignores_a_stream_started_on_the_line",
     "    if (SD_StreamingIsLive()) {\n        pSDCardRuntimeConfig->opGetTagValid = false;",
     "    if (0) {\n        pSDCardRuntimeConfig->opGetTagValid = false;",
     "a_stream_started_later_on_the_line_resolves_the_tagged_get_with_221"),
    ("line_end_ignores_a_lost_transport",
     "if (overTcp ? !wifi_tcp_server_ConnIsCurrent(generation) : !UsbCdc_IsConfigured()) {",
     "if (0) {",
     "a_transport_lost_later_on_the_line_resolves_the_tagged_get_with_an_error"),
    ("line_end_refusal_keeps_the_claim",
     "        sd_card_manager_ReleaseClaim();\n        LOG_E(\"[SD] tagged GET dropped at end of line: its transport is gone\");",
     "        LOG_E(\"[SD] tagged GET dropped at end of line: its transport is gone\");",
     "a_transport_lost_later_on_the_line_resolves_the_tagged_get_with_an_error"),
    ("untagged_get_made_pending",
     "    if (haveTag) {\n        /* fw#1265 round 4: DO NOT arm yet.",
     "    if (1) {\n        /* fw#1265 round 4: DO NOT arm yet.",
     "an_untagged_get_in_a_compound_line_is_armed_inside_the_line_as_on_main"),
)


class Refused(Exception):
    pass


def handler_text(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        src = fh.read()
    body = hf.extract(src, "x %s(" % FUNC)
    if body is None:
        raise Refused("no definition of %s in %s" % (FUNC, path))
    line_end = hf.extract(src, "x %s(" % FUNC_LINE_END)
    if line_end is None:
        print("note: %s has no %s; using the no-op stand-in" % (path, FUNC_LINE_END))
        line_end = LINE_END_FALLBACK
    return body + "\n\n" + line_end


def render(body):
    with open(SCAFFOLD, "r", encoding="utf-8") as fh:
        text = fh.read()
    ph = "/*@@FUNCS@@*/"
    if text.count(ph) != 1:
        raise Refused("scaffold placeholder not found exactly once")
    return text.replace(ph, body)


def compile_run(text, workdir, tag):
    for s in LIBSCPI_SRCS:
        if not os.path.isfile(s):
            raise Refused("libscpi source missing: %s" % s)
    src = os.path.join(workdir, "t1265p_%s.c" % tag)
    exe = os.path.join(workdir, "t1265p_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    # USE_DEVICE_DEPENDENT_ERROR_INFORMATION=0 matches the firmware target
    # (see the SCPI999_BIN comment in the Makefile).
    cmd = [cc, "-std=gnu11", "-O0", "-g", "-Werror=unused-function",
           "-DUSE_DEVICE_DEPENDENT_ERROR_INFORMATION=0",
           "-I", HERE, "-I", os.path.join(LIBSCPI, "inc"), "-I", RYU_DIR,
           "-o", exe, src] + LIBSCPI_SRCS + [DISPATCH_STUB, "-lm"]
    if tag != "base":
        cmd.insert(1, "-w")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=30)
    return rp.returncode, rp.stdout, exe


def main(argv):
    sd_src = SD_SRC
    if "--sd-src" in argv:
        sd_src = os.path.abspath(argv[argv.index("--sd-src") + 1])
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    body = handler_text(sd_src)
    with tempfile.TemporaryDirectory(prefix="t1265p_") as wd:
        rc, out, base_exe = compile_run(render(body), wd, "base")
        sys.stdout.write(out if rc != 0 else "")
        print("baseline: %s" % (out.strip().splitlines() or ["(no output)"])[-1])
        if rc != 0:
            print("BASELINE FAILED")
            return 1
        if "--baseline-only" in argv:
            return 0
        survived = []
        for name, old, new, case in MUTANTS:
            if body.count(old) != 1:
                raise Refused("mutant %s: text found %d times, need 1" %
                              (name, body.count(old)))
            mutated = body.replace(old, new)
            rc, out, _ = compile_run(render(mutated), wd, "m")
            red = ("[FAIL] %s" % case) in out
            killed = (rc != 0) and red
            print("  mutant %-48s -> %s%s" % (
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
