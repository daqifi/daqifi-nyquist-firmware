#!/usr/bin/env python3
"""fw#1265: run the REAL SCPI_StorageSDGetData against host stand-ins.

Extracts the handler VERBATIM from SCPIStorageSD.c (with `hash_function.py`'s
extractor, the same definition rule the #1160 and #971 tests use), splices it
into `test_1265_sd_get_handler.scaffold.c`, compiles and RUNS it, then does the
same for each MUTANT of that text and requires the NAMED case to go red.

  python3 check_1265_sd_get_handler.py                  # baseline + mutants
  python3 check_1265_sd_get_handler.py --out BIN        # publish the binary
  python3 check_1265_sd_get_handler.py --sd-src PATH --baseline-only
        # run the same cases against another revision of the handler (for
        # example origin/main's, to watch them go red)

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

SD_SRC = os.path.join(HERE, "..", "..", "firmware", "src", "services", "SCPI",
                      "SCPIStorageSD.c")
SCAFFOLD = os.path.join(HERE, "test_1265_sd_get_handler.scaffold.c")
FUNC = "SCPI_StorageSDGetData"

# (name, old text, new text, case that must go red). Each `old` must occur
# exactly once in the handler.
MUTANTS = (
    ("stream_check_removed",
     "if (haveTag && SD_StreamingIsLive()) {",
     "if (0) {",
     "tagged_get_is_refused_while_streaming_with_no_sd_activity"),
    ("stream_check_also_refuses_untagged",
     "if (haveTag && SD_StreamingIsLive()) {",
     "if (SD_StreamingIsLive()) {",
     "untagged_get_during_a_stream_is_not_refused_unchanged_from_main"),
    ("stream_refusal_wrong_code",
     "SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);",
     "SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);",
     "tagged_get_is_refused_while_streaming_with_no_sd_activity"),
    ("tag_zero_read_as_absent",
     "pSDCardRuntimeConfig->opGetTagValid = haveTag;",
     "pSDCardRuntimeConfig->opGetTagValid = (tagValue != 0u);",
     "tag_zero_is_a_tag_not_an_absence"),
    ("validity_flag_not_written",
     "pSDCardRuntimeConfig->opGetTagValid = haveTag;",
     "(void) 0;",
     "a_tagged_get_does_not_leak_its_tag_into_the_next_untagged_get"),
    ("tag_not_stored",
     "pSDCardRuntimeConfig->opGetTag = haveTag ? tagValue : 0u;",
     "pSDCardRuntimeConfig->opGetTag = 0u;",
     "tagged_get_arms_with_the_tag"),
    ("unlexable_tag_downgraded_to_untagged",
     "} else if (tagTok.type == SCPI_TOKEN_UNKNOWN) {",
     "} else if (0) {",
     "an_unlexable_tag_is_refused_not_downgraded_to_untagged"),
    ("non_numeric_tag_not_refused",
     "if (tagTok.type != SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA) {",
     "if (0) {",
     "a_non_numeric_tag_is_a_type_error"),
    ("radix_tag_accepted",
     "if (tagTok.type != SCPI_TOKEN_DECIMAL_NUMERIC_PROGRAM_DATA) {",
     "if (!SCPI_ParamIsNumber(&tagTok, FALSE)) {",
     "a_radix_tag_is_refused_not_echoed_as_the_wrong_number"),
    ("third_parameter_not_checked",
     "if (SCPI_Parameter(context, &extraTok, FALSE)) {",
     "if (0) {",
     "a_third_parameter_is_refused_before_anything_is_armed"),
    ("range_reported_as_illegal_value",
     "SCPI_ErrorPush(context, SCPI_ERROR_DATA_OUT_OF_RANGE);",
     "SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);",
     "out_of_range_tag_is_refused_not_saturated"),
    ("tag_status_ignored",
     "switch (sd_get_tag_parse(tagTok.ptr, (size_t) tagTok.len, &tagValue)) {",
     "switch (SD_GET_TAG_OK + 0 * (int) sd_get_tag_parse(tagTok.ptr, (size_t) tagTok.len, &tagValue)) {",
     "negative_tag_is_refused_at_the_command_boundary"),
)


class Refused(Exception):
    pass


def handler_text(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        src = fh.read()
    body = hf.extract(src, "x %s(" % FUNC)
    if body is None:
        raise Refused("no definition of %s in %s" % (FUNC, path))
    return body


def render(body):
    with open(SCAFFOLD, "r", encoding="utf-8") as fh:
        text = fh.read()
    ph = "/*@@FUNCS@@*/"
    if text.count(ph) != 1:
        raise Refused("scaffold placeholder not found exactly once")
    return text.replace(ph, body)


def compile_run(text, workdir, tag):
    src = os.path.join(workdir, "t1265h_%s.c" % tag)
    exe = os.path.join(workdir, "t1265h_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    cmd = [cc, "-std=c11", "-O0", "-g", "-Werror=unused-function",
           "-I", HERE, "-o", exe, src]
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
    with tempfile.TemporaryDirectory(prefix="t1265h_") as wd:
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
            print("  mutant %-36s -> %s%s" % (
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
