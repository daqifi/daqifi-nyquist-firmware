#!/usr/bin/env python3
"""fw#1265: prove test_1265_sd_get_frame.c can fail.

Compiles the test against the REAL sd_get_frame.h (baseline: must pass), then
against one MUTANT of the header at a time and requires each mutant to turn the
NAMED case red. A mutant that cannot be applied (its text is not found exactly
once) is REFUSED (exit 2), never a pass: a mutation proof that silently mutates
nothing proves nothing. A mutant that hangs counts as killed (red by timeout),
which is what an infinite padding loop looks like.

  python3 check_1265_mutants.py            # baseline + every mutant
  python3 check_1265_mutants.py --out BIN  # also publish the passing test binary

Exit 0 = baseline green and every mutant killed; 1 = a survivor or a red
baseline; 2 = could not build or apply something.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
HDR = os.path.join(HERE, "..", "..", "firmware", "src", "services",
                   "sd_card_services", "sd_get_frame.h")
TEST = os.path.join(HERE, "test_1265_sd_get_frame.c")

# (name, old text or regex, new text, the case that must go red)
MUTANTS = (
    ("ok_downgrade_removed",
     "if ((end == SD_GET_END_OK) && ((!headerOut) || (real != declared))) {",
     "if (0) {",
     "padded_bytes_never_yield_ok"),
    ("pad_loop_removed",
     "while (sent < declared) {",
     "while (0) {",
     "read_error_pads_the_block_and_ends_failed_read_k"),
    ("pad_short_write_ignored",
     "if (took < chunk) {\n                return false;",
     "if (took == 0u && 0) {\n                return false;",
     "transport_that_stops_during_padding_gets_no_end_line"),
    ("eof_size_vs_read_collapsed",
     re.compile(r"end = \(o->file_size\(o->ctx\) != declared\) \? SD_GET_END_SIZE\s*: SD_GET_END_READ;"),
     "end = SD_GET_END_READ;",
     "file_shrunk_is_failed_size_k_and_the_block_is_still_n"),
    ("final_size_recheck_removed",
     "end = (o->file_size(o->ctx) == declared) ? SD_GET_END_OK",
     "end = (1) ? SD_GET_END_OK",
     "file_grown_never_overruns_the_block_and_is_failed_size"),
    ("read_not_clamped_to_owed",
     "const size_t want = (owed < bufMax) ? (size_t) owed : bufMax;",
     "const size_t want = bufMax;",
     "a_read_is_never_asked_for_more_than_is_owed"),
    ("abort_ignored",
     "if (o->abort_requested(o->ctx)) {",
     "if (0) {",
     "abort_pads_and_ends_failed_abort_k"),
    ("unframeable_size_check_removed",
     "if ((declared < 0) || ((uint32_t) declared > SD_GET_MAX_BLOCK_BYTES)) {",
     "if (0) {",
     "unframeable_size_fails_before_any_data"),
    ("zero_buffer_check_removed",
     "if (bufMax == 0u) {",
     "if (0) {",
     "buffer_failure_reads_nothing_and_ends_failed_buffer"),
    ("pre_header_failure_has_no_header",
     "off = sd_get_format_header(line, sizeof(line), tag, 0u);",
     "off = 0u;",
     "open_failure_is_header_empty_block_and_failed_open_in_one_write"),
    ("tag_zero_refused",
     "if ((p[i] == '0') && ((len - i) > 1u)) {",
     "if ((p[i] == '0')) {",
     "tag_parse_accepts_plain_decimal_including_zero"),
    ("negative_tag_accepted",
     "if (p[0] == '-') {\n        return SD_GET_TAG_NEGATIVE;",
     "if (p[0] == '-') {\n        i = 1u;",
     "tag_parse_refuses_negative_malformed_and_out_of_range"),
    ("tag_range_not_checked",
     "if (v > 4294967295u) {",
     "if (0) {",
     "tag_parse_refuses_negative_malformed_and_out_of_range"),
    ("leading_zeros_accepted",
     "if ((p[i] == '0') && ((len - i) > 1u)) {\n        return SD_GET_TAG_MALFORMED;\n    }",
     "",
     "tag_parse_refuses_negative_malformed_and_out_of_range"),
    ("end_line_ok_prints_wrong_count",
     'SD_GET_EOF_TOKEN " OK %u\\r\\n", (unsigned) k);',
     'SD_GET_EOF_TOKEN " OK %u\\r\\n", (unsigned) (k + 1u));',
     "ok_path_block_is_exact_and_end_line_is_ok"),
    ("pending_take_does_not_clear",
     "    p->owner = NULL;\n    return true;",
     "    return true;",
     "a_pending_release_is_taken_exactly_once_and_only_by_its_owner"),
    ("pending_take_ignores_the_owner",
     "if ((owner == NULL) || (p->owner != owner)) {",
     "if (p->owner == NULL) {",
     "a_pending_release_is_taken_exactly_once_and_only_by_its_owner"),
    ("header_digit_count_wrong",
     'snprintf(out, cap, "#SDGET %u\\r\\n#%d%s", (unsigned) tag, dl,',
     'snprintf(out, cap, "#SDGET %u\\r\\n#%d%s", (unsigned) tag, dl + 1,',
     "header_framing_is_exact"),
)


class Refused(Exception):
    pass


def compile_run(hdr_path, workdir, tag):
    exe = os.path.join(workdir, "t1265_%s" % tag)
    cc = os.environ.get("CC", "gcc")
    cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-O0", "-g",
           "-Werror=unused-function", "-DSD_GET_FRAME_HDR=\"%s\"" % hdr_path,
           "-I", HERE, "-o", exe, TEST]
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    try:
        rp = subprocess.run([exe], capture_output=True, text=True, timeout=20)
        return rp.returncode, rp.stdout, exe
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        return 124, out + "\n[TIMEOUT]", exe


def main(argv):
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    with open(HDR, "r", encoding="utf-8", newline="") as fh:
        text = fh.read()
    # .gitattributes checks *.h out as CRLF; the "\n" patterns need LF.
    norm = text.replace("\r\n", "\n")
    with tempfile.TemporaryDirectory(prefix="t1265_") as wd:
        base_hdr = os.path.join(wd, "sd_get_frame.h")
        with open(base_hdr, "w", encoding="utf-8", newline="") as fh:
            fh.write(norm)
        rc, out, base_exe = compile_run(base_hdr, wd, "base")
        if rc != 0:
            sys.stdout.write(out)
            print("BASELINE FAILED")
            return 1
        print("baseline: %s" % out.strip().splitlines()[-1])
        survived = []
        for name, old, new, case in MUTANTS:
            if isinstance(old, str):
                if norm.count(old) != 1:
                    raise Refused("mutant %s: text found %d times, need 1" %
                                  (name, norm.count(old)))
                mutated = norm.replace(old, new)
            else:
                if len(old.findall(norm)) != 1:
                    raise Refused("mutant %s: pattern found %d times, need 1" %
                                  (name, len(old.findall(norm))))
                mutated = old.sub(new, norm)
            if mutated == norm:
                raise Refused("mutant %s changed nothing" % name)
            mh = os.path.join(wd, "m_%s.h" % name)
            with open(mh, "w", encoding="utf-8", newline="") as fh:
                fh.write(mutated)
            rc, out, _ = compile_run(mh, wd, "m")
            red = ("[FAIL] %s" % case) in out
            killed = (rc != 0) and (red or rc == 124)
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
