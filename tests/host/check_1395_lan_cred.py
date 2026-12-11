#!/usr/bin/env python3
"""#1395: run the REAL LAN:SSID / LAN:PASs setters behind the REAL libscpi.

Extracts SCPI_SafeParamString, the setters, PASSCHECK?'s getter and whatever
helper the revision has VERBATIM from SCPILAN.c (hash_function.extract, the
balanced-brace extractor the fw#1265 checks use), splices them into
`test_1395_lan_cred.scaffold.c`, links them against the vendored libscpi
sources, feeds LITERAL lines through SCPI_Input -> SCPI_Parse and RUNS it; then
does the same for each MUTANT of the extracted text and requires the NAMED case
to go red. The WINC bounds are read out of the vendor headers and passed with
-D, never hand-copied.

  python3 check_1395_lan_cred.py                       # baseline + mutants
  python3 check_1395_lan_cred.py --out BIN             # publish the binary
  python3 check_1395_lan_cred.py --src PATH --baseline-only
        # the same cases against another revision of SCPILAN.c (for example
        # main's, to watch them go red)

Exit 0 = baseline green and every mutant killed; 1 = red baseline or survivor;
2 = could not build or apply something (never a pass).
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hash_function as hf          # noqa: E402

FW = os.path.join(HERE, "..", "..", "firmware", "src")
LAN_SRC = os.path.join(FW, "services", "SCPI", "SCPILAN.c")
WINC = os.path.join(FW, "config", "default", "driver", "winc", "include")
WDRV_COMMON = os.path.join(WINC, "wdrv_winc_common.h")
M2M_TYPES = os.path.join(WINC, "drv", "driver", "m2m_types.h")
SCAFFOLD = os.path.join(HERE, "test_1395_lan_cred.scaffold.c")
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
# harness links the real parser.c without SCPIInterface.c (pass-through).
DISPATCH_STUB = os.path.join(HERE, "stubs", "scpi_dispatch_passthrough.c")

# In dependency order, so no prototype is needed. `required` False: a revision
# may lack it (main has SCPI_LANStringSetImpl and no helper; this fix the
# reverse), and the cases decide whether that revision is correct.
FUNCS = (
    ("SCPI_SafeParamString", True),
    ("SCPI_LANStringSetImpl", False),
    ("SCPI_LANNoFurtherParameter", False),
    ("SCPI_LANSsidSet", True),
    ("SCPI_LANPasskeySet", True),
    ("SCPI_LANPasskeyGet", True),
)
CONSTS = ((WDRV_COMMON, "WDRV_WINC_MAX_SSID_LEN"), (WDRV_COMMON, "WDRV_WINC_PSK_LEN"),
          (M2M_TYPES, "M2M_MIN_PSK_LEN"), (M2M_TYPES, "M2M_MAX_PSK_LEN"))

# (name, old text, new text, case that must go red). Each `old` must occur
# exactly once in the extracted text.
MUTANTS = (
    ("no_minimum_length",
     "bool keyOk = (len >= (size_t) (M2M_MIN_PSK_LEN - 1)) &&",
     "bool keyOk = (1) &&",
     "a_7_character_passphrase_is_refused_with_224_and_stages_nothing"),
    ("minimum_off_by_one_high",
     "bool keyOk = (len >= (size_t) (M2M_MIN_PSK_LEN - 1)) &&",
     "bool keyOk = (len >= (size_t) (M2M_MIN_PSK_LEN)) &&",
     "an_8_character_passphrase_is_staged"),
    ("raw_psk_length_excluded",
     "(len <= (size_t) WDRV_WINC_PSK_LEN);",
     "(len < (size_t) WDRV_WINC_PSK_LEN);",
     "a_64_hex_digit_raw_psk_is_staged"),
    ("hex_check_skipped",
     "if (keyOk && len == (size_t) WDRV_WINC_PSK_LEN) {",
     "if (0) {",
     "a_64_character_key_that_is_not_hex_is_refused_with_224"),
    ("hex_check_upper_case_refused",
     "(c >= 'A' && c <= 'F')",
     "0",
     "a_64_hex_digit_raw_psk_is_staged"),
    ("refusal_with_the_wrong_code",
     "SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);\n        return SCPI_RES_ERR;\n    }\n\n    memcpy(pRunTimeWifiSettings->passKey",
     "SCPI_ErrorPush(context, SCPI_ERROR_EXECUTION_ERROR);\n        return SCPI_RES_ERR;\n    }\n\n    memcpy(pRunTimeWifiSettings->passKey",
     "a_7_character_passphrase_is_refused_with_224_and_stages_nothing"),
    ("refusal_still_stages",
     "    if (!keyOk) {\n        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);\n        return SCPI_RES_ERR;\n    }",
     "    if (!keyOk) {\n        SCPI_ErrorPush(context, SCPI_ERROR_ILLEGAL_PARAMETER_VALUE);\n    }",
     "a_7_character_passphrase_is_refused_with_224_and_stages_nothing"),
    ("pas_does_not_check_for_a_further_parameter",
     "    if (!SCPI_LANNoFurtherParameter(context)) {     /* #1395: see the helper */\n        return SCPI_RES_ERR;\n    }",
     "",
     "a_second_parameter_to_pas_is_refused_with_108_and_stages_nothing"),
    ("ssid_does_not_check_for_a_further_parameter",
     "    if (!SCPI_LANNoFurtherParameter(context)) {\n        return SCPI_RES_ERR;\n    }\n    memcpy(pRunTimeWifiSettings->ssid",
     "    memcpy(pRunTimeWifiSettings->ssid",
     "a_second_parameter_to_ssid_is_refused_with_108_and_stages_nothing"),
    ("ssid_staged_before_the_check",
     "    if (!SCPI_LANNoFurtherParameter(context)) {\n        return SCPI_RES_ERR;\n    }\n    memcpy(pRunTimeWifiSettings->ssid, value, len + 1);    /* with its NUL */",
     "    memcpy(pRunTimeWifiSettings->ssid, value, len + 1);    /* with its NUL */\n    if (!SCPI_LANNoFurtherParameter(context)) {\n        return SCPI_RES_ERR;\n    }",
     "a_second_parameter_to_ssid_is_refused_with_108_and_stages_nothing"),
    ("helper_never_refuses",
     "    if (SCPI_Parameter(context, &extra, FALSE)) {\n        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);\n        return false;\n    }",
     "    (void) SCPI_Parameter(context, &extra, FALSE);",
     "a_second_parameter_to_pas_is_refused_with_108_and_stages_nothing"),
    ("helper_refuses_silently",
     "SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);\n        return false;",
     "return false;",
     "a_second_parameter_to_ssid_is_refused_with_108_and_stages_nothing"),
    ("ssid_nul_not_copied",
     "memcpy(pRunTimeWifiSettings->ssid, value, len + 1);",
     "memcpy(pRunTimeWifiSettings->ssid, value, len);",
     "a_shorter_ssid_replaces_a_longer_one_whole"),
)


class Refused(Exception):
    pass


def header_value(path, name):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        text = fh.read()
    m = re.findall(r"^\s*#\s*define\s+%s\s+(\d+)U?\b" % re.escape(name), text, re.M)
    if len(m) != 1:
        raise Refused("%s: %d #define(s) of %s, need exactly 1" % (path, len(m), name))
    return int(m[0])


def funcs_text(path):
    with open(path, "r", encoding="utf-8", errors="strict") as fh:
        src = fh.read().replace("\r\n", "\n")
    parts = []
    for name, required in FUNCS:
        body = hf.extract(src, "x %s(" % name)
        if body is None:
            if required:
                raise Refused("no definition of %s in %s" % (name, path))
            continue
        parts.append(body)
    return "\n\n".join(parts)


def render(body):
    with open(SCAFFOLD, "r", encoding="utf-8") as fh:
        text = fh.read()
    ph = "/*@@FUNCS@@*/"
    if text.count(ph) != 1:
        raise Refused("scaffold placeholder not found exactly once")
    return text.replace(ph, body)


def compile_run(text, workdir, tag, defines):
    for s in LIBSCPI_SRCS + [DISPATCH_STUB]:
        if not os.path.isfile(s):
            raise Refused("source missing: %s" % s)
    src = os.path.join(workdir, "t1395_%s.c" % tag)
    exe = os.path.join(workdir, "t1395_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    # USE_DEVICE_DEPENDENT_ERROR_INFORMATION=0 matches the firmware target
    # (see the SCPI999_BIN comment in the Makefile).
    cmd = [cc, "-std=gnu11", "-O0", "-g", "-Werror=unused-function",
           "-DUSE_DEVICE_DEPENDENT_ERROR_INFORMATION=0"] + defines + [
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
    src = LAN_SRC
    if "--src" in argv:
        src = os.path.abspath(argv[argv.index("--src") + 1])
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    defines = ["-D%s=%d" % (n, header_value(p, n)) for p, n in CONSTS]
    body = funcs_text(src)
    with tempfile.TemporaryDirectory(prefix="t1395_") as wd:
        rc, out, base_exe = compile_run(render(body), wd, "base", defines)
        if rc != 0 or "--baseline-only" in argv:
            sys.stdout.write(out)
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
            rc, out, _ = compile_run(render(body.replace(old, new)), wd, "m", defines)
            killed = (rc != 0) and ("[FAIL] %s" % case) in out
            print("  mutant %-46s -> %s%s" % (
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
    except (Refused, hf.UnaccountedOccurrence if hasattr(hf, "UnaccountedOccurrence") else Refused) as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
