#!/usr/bin/env python3
"""fw#1401: run the REAL SCPI_DispatchEnter behind the REAL libscpi.

Extracts SCPI_DispatchUncounted, SCPI_DispatchEnter and SCPI_DispatchExit
VERBATIM from SCPIInterface.c (hash_function.extract, the rule the other
splicing harnesses use) and inlines the whole of SCPIGateValue.h, splices both
into `test_1401_param_bound.scaffold.c`, links the vendored libscpi sources --
WITHOUT the dispatch pass-through stub, since the real hooks are the subject --
feeds LITERAL command lines through SCPI_Input -> SCPI_Parse and RUNS it; then
does the same for each MUTANT of the spliced text and requires the NAMED case
to go red.

  python3 check_1401_param_bound.py              # baseline + mutants
  python3 check_1401_param_bound.py --out BIN    # publish the binary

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
IFACE = os.path.join(FW, "services", "SCPI", "SCPIInterface.c")
GATE_H = os.path.join(FW, "services", "SCPI", "SCPIGateValue.h")
SCAFFOLD = os.path.join(HERE, "test_1401_param_bound.scaffold.c")
LIBSCPI = os.path.join(FW, "libraries", "scpi", "libscpi")
LIBSCPI_SRCS = [os.path.join(LIBSCPI, "src", n) for n in (
    "error.c", "fifo.c", "ieee488.c", "minimal.c", "parser.c", "units.c",
    "utils.c", "lexer.c", "expression.c")]
# #1375: utils.c renders doubles through Util/DoubleFmt.h, whose digits come
# from the vendored Ryu printer, built by Util/DoubleFmtRyu.c (which needs
# Ryu's root on the include path). Same unit the Makefile's LIBSCPI_SRCS adds.
RYU_DIR = os.path.join(FW, "third_party", "ryu")
LIBSCPI_SRCS.append(os.path.join(FW, "Util", "DoubleFmtRyu.c"))
SIGS = ("static bool SCPI_DispatchUncounted(",
        "scpi_bool_t SCPI_DispatchEnter(",
        "void SCPI_DispatchExit(")

STATIC_ASSERT = "<refused at compile time by a _Static_assert>"

# (name, file, old text, new text, case that must go red). `file` is "funcs"
# (the spliced SCPIInterface.c text) or "gate" (SCPIGateValue.h). Each `old`
# must occur exactly once in its text.
MUTANTS = (
    ("refusal_removed", "funcs",
     "    if (SCPI_ParamCountRefused(cmd->tag,",
     "    if (0 && SCPI_ParamCountRefused(cmd->tag,",
     "an_over_long_setter_is_refused_before_its_callback_with_one_minus_108"),
    ("refusal_runs_the_callback", "funcs",
     "        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);\n"
     "        return FALSE;",
     "        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);\n"
     "        return TRUE;",
     "an_over_long_setter_is_refused_before_its_callback_with_one_minus_108"),
    ("refusal_wrong_code", "funcs",
     "SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);",
     "SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);",
     "an_over_long_setter_is_refused_before_its_callback_with_one_minus_108"),
    # Silent FALSE: libscpi's own post-check then pushes the same -108, but
    # through its line_open/first_output restore, which drops the terminator
    # of a line whose last unit is the refused query.
    ("refusal_silent", "funcs",
     "SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);",
     "(void) 0;",
     "a_refused_query_in_a_compound_line_keeps_its_neighbours_and_terminator"),
    ("refusal_counted_in_flight", "funcs",
     "        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);",
     "        (void) Streaming_TryEnterGatedCommand();\n"
     "        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);",
     "the_refusal_precedes_the_gate_and_is_never_counted"),
    ("refusal_reads_a_constant_count", "funcs",
     "context->parser_state.numberOfParameters)) {",
     "1)) {",
     "an_over_long_query_is_refused_and_does_not_reply"),
    ("off_by_one_lenient", "gate",
     "return count > (int)(enc - 1);",
     "return count > (int)enc;",
     "an_over_long_setter_is_refused_before_its_callback_with_one_minus_108"),
    ("off_by_one_strict", "gate",
     "return count > (int)(enc - 1);",
     "return count >= (int)(enc - 1);",
     "a_setter_at_its_maximum_runs"),
    # No mutant drops `(count < 0)`: it is EQUIVALENT, because -1 > enc - 1
    # is false for every enc >= 1, so the comparison alone already passes -1.
    # The guard states the rule; an_unlexable_list_still_reaches_the_callback
    # pins the behaviour either way.
    ("unmarked_row_refused", "gate",
     "if ((enc == 0) || (count < 0)) {",
     "if (count < 0) {",
     "a_row_without_a_maximum_keeps_the_old_behaviour"),
    ("gate_reads_the_whole_tag", "gate",
     "if ((tag & (SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION)) != 0) {",
     "if ((tag & ~SCPI_TAG_STANDBY) != 0) {",
     "a_maximum_in_the_tag_changes_no_gate_decision"),
    # These two must not COMPILE: the header's _Static_asserts refuse them.
    ("maximum_shares_a_gate_bit", "gate",
     "#define SCPI_MAXP(n)        ((int32_t)((n) + 1) << SCPI_MAXP_SHIFT)",
     "#define SCPI_MAXP(n)        (((int32_t)((n) + 1) << SCPI_MAXP_SHIFT) | 1)",
     STATIC_ASSERT),
    ("maximum_field_moved_onto_the_gate_bits", "gate",
     "#define SCPI_MAXP_SHIFT     8",
     "#define SCPI_MAXP_SHIFT     1",
     STATIC_ASSERT),
)


class Refused(Exception):
    pass


def funcs_text():
    with open(IFACE, "r", encoding="utf-8", errors="strict") as fh:
        src = fh.read().replace("\r\n", "\n")
    parts = []
    for sig in SIGS:
        body = hf.extract(src, sig)
        if body is None:
            raise Refused("no definition of %s in %s" % (sig, IFACE))
        parts.append(body)
    return "\n\n".join(parts)


def gate_text():
    with open(GATE_H, "r", encoding="utf-8", errors="strict") as fh:
        return fh.read().replace("\r\n", "\n")


def render(funcs, gate):
    with open(SCAFFOLD, "r", encoding="utf-8") as fh:
        text = fh.read()
    for ph in ("/*@@FUNCS@@*/", "/*@@GATEVALUE@@*/"):
        if text.count(ph) != 1:
            raise Refused("scaffold placeholder %s not found exactly once" % ph)
    return text.replace("/*@@GATEVALUE@@*/", gate).replace("/*@@FUNCS@@*/",
                                                          funcs)


class StaticAssertRefused(Exception):
    pass


def compile_run(text, workdir, tag):
    for s in LIBSCPI_SRCS:
        if not os.path.isfile(s):
            raise Refused("libscpi source missing: %s" % s)
    src = os.path.join(workdir, "t1401_%s.c" % tag)
    exe = os.path.join(workdir, "t1401_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    cmd = [cc, "-std=gnu11", "-O0", "-g", "-Werror=unused-function",
           "-DUSE_DEVICE_DEPENDENT_ERROR_INFORMATION=0",
           "-I", HERE, "-I", os.path.join(LIBSCPI, "inc"), "-I", RYU_DIR,
           "-o", exe, src] + LIBSCPI_SRCS + ["-lm"]
    if tag != "base":
        cmd.insert(1, "-w")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        if tag != "base" and "static assertion failed" in cp.stderr:
            raise StaticAssertRefused(cp.stderr)
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=30)
    return rp.returncode, rp.stdout, exe


def main(argv):
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    funcs, gate = funcs_text(), gate_text()
    with tempfile.TemporaryDirectory(prefix="t1401_") as wd:
        rc, out, base_exe = compile_run(render(funcs, gate), wd, "base")
        sys.stdout.write(out if rc != 0 else "")
        print("baseline: %s" % (out.strip().splitlines() or ["(no output)"])[-1])
        if rc != 0:
            print("BASELINE FAILED")
            return 1
        survived = []
        for name, where, old, new, case in MUTANTS:
            text = funcs if where == "funcs" else gate
            if text.count(old) != 1:
                raise Refused("mutant %s: text found %d times in %s, need 1"
                              % (name, text.count(old), where))
            mutated = text.replace(old, new)
            rendered = (render(mutated, gate) if where == "funcs"
                        else render(funcs, mutated))
            try:
                rc, out, _ = compile_run(rendered, wd, "m")
                killed = (case != STATIC_ASSERT and rc != 0
                          and ("[FAIL] %s" % case) in out)
            except StaticAssertRefused:
                killed = case == STATIC_ASSERT
            print("  mutant %-34s -> %s%s" % (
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
