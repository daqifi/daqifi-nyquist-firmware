#!/usr/bin/env python3
"""#1434: CONFigure:ADC:SINGleend <mask> refuses a bit its query cannot report.

Two halves, both run in the test binary's own Makefile recipe so neither can be
skipped alone.

BEHAVIOUR. Extracts AdcSingleEndReportableMask VERBATIM from SCPIADC.c
(hash_function.extract, balanced braces), compiles it against the REAL
Util/AdcEnableMask.h with a stub board table and ADC_FindChannelIndex, and runs
the cases below; then does the same for each MUTANT and requires the NAMED
case to go red.

WIRING (W1-W5), on SCPIADC.c with comments removed:
  W1  neither SCPI_ADCChanSingleEndGet nor ADCChanSingleEndSetClaimed reads
      BoardVariant -- the user-channel bound lives only in the helper;
  W2  the getter takes its set from AdcSingleEndReportableMask and builds its
      reply only from bits of it;
  W3  the setter calls AdcEnableMask_WithinBits(param1, r) exactly once,
      where r is a local initialised once from AdcSingleEndReportableMask and
      never reassigned;
  W4  that call comes before the mask branch's IsDifferential write and
      before ADC_WriteChannelStateAll, so a refused mask changes nothing;
  W5  the setter's mask loop writes only bits of that set.
--self-test proves each pin fires on a mutant of the real source.

WHAT THIS CANNOT SEE: that the refusal pushes -222 and leaves every channel's
state unchanged on a device. The bench companion test in
daqifi-python-test-suite covers that end to end.

  python3 check_1434_singleend_mask.py [--out BIN]
  python3 check_1434_singleend_mask.py --self-test     # the wiring pin only

Exit 0 = green and every mutant killed; 1 = a finding; 2 = could not build.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hash_function as hf                                  # noqa: E402
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                           function_span)

FW = os.path.join(HERE, "..", "..", "firmware", "src")
SRC = os.path.join(FW, "services", "SCPI", "SCPIADC.c")
HDR_DIR = os.path.join(FW, "Util")
HDR = os.path.join(HDR_DIR, "AdcEnableMask.h")

HELPER = "AdcSingleEndReportableMask"
GETTER = "SCPI_ADCChanSingleEndGet"
SETTER = "ADCChanSingleEndSetClaimed"


class Refused(Exception):
    pass


SCAFFOLD = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "AdcEnableMask.h"

/* Only the members the helper reads. */
typedef struct { uint8_t BoardVariant; } tBoardConfig;
typedef struct { size_t Size; } AInArray;

/* The board table: the channel id held at each slot. */
static const int *g_ids;
static size_t g_n;
size_t ADC_FindChannelIndex(uint8_t id) {
    for (size_t k = 0; k < g_n; ++k) {
        if (g_ids[k] == (int) id) {
            return k;
        }
    }
    return (size_t) -1;
}

/*@@FUNCS@@*/

static int g_fail;
static void check(const char *name, bool ok) {
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) {
        g_fail++;
    }
}

static uint32_t reportable(uint8_t variant, const int *ids, size_t n) {
    tBoardConfig b = { variant };
    AInArray a = { n };
    g_ids = ids;
    g_n = n;
    return AdcSingleEndReportableMask(&b, &a);
}

/* NQ1BoardConfig.c: user ids 0..15 at slots 0..15, monitoring 248..255. */
static const int NQ1[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
                           15, 248, 249, 250, 251, 252, 253, 254, 255 };
/* NQ3: user ids 0..7, then monitoring entries. */
static const int NQ3[] = { 0, 1, 2, 3, 4, 5, 6, 7,
                           248, 249, 250, 251, 252, 253, 254, 255 };
/* A table that also holds ids 8..15: on NQ3 they are still not user channels. */
static const int NQ3_WIDE[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
                                14, 15 };
/* NQ1 with no entry for channel 5. */
static const int NQ1_HOLE[] = { 0, 1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14,
                                15, 248 };

static bool every_subset_accepted(uint32_t rep) {
    for (uint32_t m = 0; m <= 0xFFFFu; ++m) {
        if ((m & ~rep) == 0u && !AdcEnableMask_WithinBits((int32_t) m, rep)) {
            return false;
        }
    }
    return true;
}

static bool every_outside_bit_refused(uint32_t rep) {
    for (unsigned b = 0; b < 32u; ++b) {
        uint32_t bit = 1u << b;
        if ((rep & bit) == 0u
                && AdcEnableMask_WithinBits((int32_t) (rep | bit), rep)) {
            return false;
        }
    }
    return true;
}

#define N(a) (sizeof(a) / sizeof((a)[0]))

int main(void) {
    const uint32_t nq1 = reportable(1, NQ1, N(NQ1));
    const uint32_t nq3 = reportable(3, NQ3, N(NQ3));
    check("nq1_reports_the_16_user_channels", nq1 == 0xFFFFu);
    check("nq3_reports_the_8_user_channels", nq3 == 0x00FFu);
    check("nq3_bound_is_the_variant_not_the_table",
          reportable(3, NQ3_WIDE, N(NQ3_WIDE)) == 0x00FFu);
    check("a_channel_with_no_table_entry_is_not_reportable",
          reportable(1, NQ1_HOLE, N(NQ1_HOLE)) == (0xFFFFu & ~(1u << 5)));
    check("every_nq1_query_reply_is_accepted", every_subset_accepted(nq1));
    check("every_nq3_query_reply_is_accepted", every_subset_accepted(nq3));
    check("every_bit_outside_the_set_is_refused_nq1",
          every_outside_bit_refused(nq1));
    check("every_bit_outside_the_set_is_refused_nq3",
          every_outside_bit_refused(nq3));
    check("issue_65536_refused_on_nq1", !AdcEnableMask_WithinBits(65536, nq1));
    check("issue_minus_1_refused", !AdcEnableMask_WithinBits(-1, nq1)
                                   && !AdcEnableMask_WithinBits(-1, nq3));
    check("int32_min_refused", !AdcEnableMask_WithinBits(INT32_MIN, nq1));
    check("nq3_bits_8_to_15_refused", !AdcEnableMask_WithinBits(0xFF00, nq3)
                                      && !AdcEnableMask_WithinBits(0x0100, nq3));
    check("zero_accepted", AdcEnableMask_WithinBits(0, nq1)
                           && AdcEnableMask_WithinBits(0, nq3));
    check("the_hole_bit_is_refused",
          !AdcEnableMask_WithinBits(1 << 5,
                                    reportable(1, NQ1_HOLE, N(NQ1_HOLE))));
    printf("%s: %d failed\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
"""

# (name, old text in the extracted helper OR the header, replacement, case)
HELPER_MUTANTS = (
    ("nq3_bound_15", "(pBoardConfig->BoardVariant == 3) ? 7u : 15u",
     "(pBoardConfig->BoardVariant == 3) ? 15u : 15u",
     "nq3_bound_is_the_variant_not_the_table"),
    ("no_table_entry_check",
     "if (ADC_FindChannelIndex((uint8_t) i) <\n"
     "                (size_t) pBoardConfigAInChannels->Size) {",
     "if (1) {", "a_channel_with_no_table_entry_is_not_reportable"),
    ("bound_off_by_one", "i <= maxUserChannel", "i < maxUserChannel",
     "nq1_reports_the_16_user_channels"),
)
HEADER_MUTANTS = (
    ("rule_ignores_bit_31", "return ((uint32_t) mask & ~reportable) == 0u;",
     "return ((uint32_t) mask & ~(reportable | 0x80000000u)) == 0u;",
     "int32_min_refused"),
    ("rule_accepts_everything", "return ((uint32_t) mask & ~reportable) == 0u;",
     "return true;", "issue_65536_refused_on_nq1"),
)


def read(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        return fh.read().replace("\r\n", "\n")


def helper_text(src):
    body = hf.extract(src, "x %s(" % HELPER)
    if body is None:
        raise Refused("no definition of %s in %s" % (HELPER, SRC))
    return body


def compile_run(body, header, workdir, tag):
    inc = os.path.join(workdir, "inc_" + tag)
    os.makedirs(inc, exist_ok=True)
    with open(os.path.join(inc, "AdcEnableMask.h"), "w", encoding="utf-8",
              newline="") as fh:
        fh.write(header)
    text = SCAFFOLD.replace("/*@@FUNCS@@*/", body)
    src = os.path.join(workdir, "t1434_%s.c" % tag)
    exe = os.path.join(workdir, "t1434_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    cmd = [cc, "-std=gnu11", "-O0", "-g", "-Wall", "-Wextra",
           "-I", inc, "-o", exe, src]
    if tag == "base":
        cmd.insert(1, "-Werror")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    return rp.returncode, rp.stdout, exe


# ---------------------------------------------------------------- wiring
def wiring(text):
    """Return a list of findings ([] = wired)."""
    code = strip_comments(text.replace("\r\n", "\n"))
    spans = {n: function_span(code, n) for n in (HELPER, GETTER, SETTER)}
    missing = ["%s: definition not found" % n for n, s in spans.items()
               if s is None]
    if missing:
        return missing
    g = code[spans[GETTER][0]:spans[GETTER][1]]
    s = code[spans[SETTER][0]:spans[SETTER][1]]
    findings = []
    # W1
    for name, body in ((GETTER, g), (SETTER, s)):
        if re.search(r"\bBoardVariant\b", body):
            findings.append("W1: %s reads BoardVariant itself (the bound "
                            "belongs to %s)" % (name, HELPER))

    def local_from_helper(body, var):
        inits = re.findall(r"\b%s\s*=\s*([^;]*);" % re.escape(var), body)
        return (len(inits) == 1 and re.fullmatch(
            r"\s*%s\s*\(\s*pBoardConfig\s*,\s*pBoardConfigAInChannels\s*\)\s*"
            % HELPER, inits[0]) is not None)

    # W2
    gloop = re.search(r"\(\s*reportable\s*&\s*\(\s*1u\s*<<\s*i\s*\)\s*\)\s*"
                      r"==\s*0u\s*\)\s*\{\s*continue\s*;", g)
    if not local_from_helper(g, "reportable") or not gloop:
        findings.append("W2: %s does not build its reply from %s's set"
                        % (GETTER, HELPER))
    # W3
    calls = list(re.finditer(r"\bAdcEnableMask_WithinBits\s*\(", s))
    call = re.search(r"\bAdcEnableMask_WithinBits\s*\(\s*param1\s*,\s*"
                     r"reportable\s*\)", s)
    if len(calls) != 1 or not call or not local_from_helper(s, "reportable"):
        findings.append("W3: %s does not call AdcEnableMask_WithinBits(param1, "
                        "reportable) once, with reportable from %s"
                        % (SETTER, HELPER))
        return findings
    # W4
    write = re.search(r"IsDifferential\s*=\s*\(\s*\(\s*uint32_t\s*\)\s*param1",
                      s)
    apply_ = re.search(r"\bADC_WriteChannelStateAll\s*\(", s)
    for what, m in (("the mask branch's IsDifferential write", write),
                    ("ADC_WriteChannelStateAll", apply_)):
        if m is None:
            findings.append("W4: %s not found in %s" % (what, SETTER))
        elif m.start() < call.start():
            findings.append("W4: the range check comes after %s" % what)
    # W5
    sloop = re.search(r"\(\s*reportable\s*&\s*\(\s*1u\s*<<\s*i\s*\)\s*\)\s*"
                      r"==\s*0u\s*\)\s*\{\s*continue\s*;", s)
    if not sloop or (write and sloop.start() > write.start()):
        findings.append("W5: %s's mask loop does not skip bits outside the set"
                        % SETTER)
    return findings


def wiring_self_test():
    real = read(SRC)
    ok = True
    if wiring(real):
        print("SELF-TEST: the real source fails: %s" % wiring(real))
        return False
    call = "AdcEnableMask_WithinBits(param1, reportable)"
    gset = ("        const uint32_t reportable =\n"
            "                AdcSingleEndReportableMask(pBoardConfig, "
            "pBoardConfigAInChannels);\n        for (i = 0; i < 32u; ++i) {")
    skip = ("            if ((reportable & (1u << i)) == 0u) {\n"
            "                continue;\n            }")
    if real.count(call) != 1 or real.count(gset) != 1 or real.count(skip) != 2:
        print("SELF-TEST: the mutation anchors are not in the source "
              "(%d, %d, %d)" % (real.count(call), real.count(gset),
                                real.count(skip)))
        return False
    first_skip = real.index(skip)        # the setter's (it comes first)
    mutants = {
        "range check removed": real.replace(call, "true"),
        "range check only in a comment":
            real.replace(call, "true /* %s */" % call),
        "setter uses its own bound":
            real.replace(call, "AdcEnableMask_WithinBits(param1, "
                               "(pBoardConfig->BoardVariant == 3) ? 0xFFu "
                               ": 0xFFFFu)"),
        "getter computes its own set":
            real.replace(gset, gset.replace(
                "AdcSingleEndReportableMask(pBoardConfig, "
                "pBoardConfigAInChannels)", "0xFFFFu")),
        "setter loop writes every bit":
            real[:first_skip] + real[first_skip + len(skip):],
        "getter loop reports every bit":
            real[:real.rindex(skip)] + real[real.rindex(skip) + len(skip):],
    }
    span = function_span(real, SETTER)
    body = real[span[0]:span[1]]
    blk_start = body.find("        if (!" + call + ")")
    blk_end = body.find("}", body.find("return SCPI_RES_ERR;", blk_start)) + 1
    tail = body.find("    if (ADC_WriteChannelStateAll()) {")
    if 0 < blk_start < blk_end < tail:
        moved = (body[:blk_start] + body[blk_end:tail]
                 + body[blk_start:blk_end] + "\n" + body[tail:])
        mutants["range check after the writes"] = (
            real[:span[0]] + moved + real[span[1]:])
    if len(mutants) != 7:
        print("SELF-TEST: could not build every mutant (%d)" % len(mutants))
        ok = False
    for name, src in mutants.items():
        if src == real:
            print("SELF-TEST: mutant %r did not change the source" % name)
            ok = False
        elif not wiring(src):
            print("SELF-TEST: mutant %r PASSED the pin" % name)
            ok = False
    print("wiring self-test: %s (%d mutants)" % ("OK" if ok else "FAILED",
                                                 len(mutants)))
    return ok


def main(argv):
    if argv[1:] == ["--self-test"]:
        return 0 if wiring_self_test() else 1
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    if not wiring_self_test():
        return 1
    src = read(SRC)
    findings = wiring(src)
    for f in findings:
        print("PIN FAILED: " + f)
    if findings:
        return 1
    print("wiring: W1-W5 hold")
    body = helper_text(src)
    header = read(HDR)
    with tempfile.TemporaryDirectory(prefix="t1434_") as wd:
        rc, out, base_exe = compile_run(body, header, wd, "base")
        if rc != 0:
            sys.stdout.write(out)
            print("BASELINE FAILED")
            return 1
        print("baseline: %s" % out.strip().splitlines()[-1])
        survived = []
        for kind, table in (("helper", HELPER_MUTANTS),
                            ("header", HEADER_MUTANTS)):
            for name, old, new, case in table:
                text = body if kind == "helper" else header
                if text.count(old) != 1:
                    raise Refused("mutant %s: text found %d times, need 1"
                                  % (name, text.count(old)))
                mb, mh = ((body.replace(old, new), header) if kind == "helper"
                          else (body, header.replace(old, new)))
                rc, out, _ = compile_run(mb, mh, wd, "m")
                killed = rc != 0 and ("[FAIL] %s" % case) in out
                print("  mutant %-26s -> %s" % (
                    name, "killed (%s)" % case if killed else "SURVIVED"))
                if not killed:
                    survived.append(name)
        if survived:
            print("SURVIVING MUTANTS: %s" % survived)
            return 1
        if out_exe:
            shutil.copyfile(base_exe, out_exe)
            shutil.copymode(base_exe, out_exe)
    print("OK: %d behaviour mutants killed; wiring pinned"
          % (len(HELPER_MUTANTS) + len(HEADER_MUTANTS)))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
