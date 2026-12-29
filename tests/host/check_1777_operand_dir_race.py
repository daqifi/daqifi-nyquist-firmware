#!/usr/bin/env python3
"""fw#1777: SD:GET, SD:CRC and SD:DELete against an SD:DIRectory that moves
between the operand's resolution and the claim. Runs the REAL handler text.

Extracts, VERBATIM (`hash_function.py`'s extractor, as check_1160/1265 do):
  SCPIStorageSD.c    SD_StripConfiguredDir, SD_ResolveOperand, SD_ClaimOrRefuse,
                     SD_ClaimOperandOrRefuse, SCPI_StorageSDCrcStart,
                     SCPI_StorageSDGetData, SCPI_StorageSDDelete
  sd_card_manager.c  sd_OperandPath (the join the SD task opens)
splices them into `test_1777_operand_dir_race.scaffold.c`, compiles and RUNS
it, then does the same for each MUTANT and requires the NAMED case to go red.
The scaffold's TryClaim stand-in performs the other transport's SD:DIRectory
write just before it grants the claim, so the race is deterministic; see its
header for what that does and does not establish.

  python3 check_1777_operand_dir_race.py               # baseline + mutants
  python3 check_1777_operand_dir_race.py --out BIN     # publish the binary
  python3 check_1777_operand_dir_race.py --must-fail-on REV
        # the handlers as they are at git revision REV (e.g. the commit before
        # #1777): requires every *_control case GREEN and every
        # *_race_prefixed case RED, i.e. the race reproduces there.

Exit 0 = baseline green and every mutant killed (or, with --must-fail-on, the
race reproduced); 1 = red baseline, a survivor, or no reproduction; 2 = could
not build or apply something (never a pass).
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

REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
SD_REL = "firmware/src/services/SCPI/SCPIStorageSD.c"
MGR_REL = "firmware/src/services/sd_card_services/sd_card_manager.c"
SCAFFOLD = os.path.join(HERE, "test_1777_operand_dir_race.scaffold.c")

# In definition order: each may call only those before it (or a stand-in).
SD_FUNCS = ("SD_StripConfiguredDir", "SD_ResolveOperand", "SD_ClaimOrRefuse",
            "SD_ClaimOperandOrRefuse", "SCPI_StorageSDCrcStart",
            "SCPI_StorageSDGetData", "SCPI_StorageSDDelete")
# Absent before #1777; the handlers there do not call it.
OPTIONAL = ("SD_ClaimOperandOrRefuse",)
MGR_FUNC = "sd_OperandPath"

RACE = ("CRC_race_prefixed", "GET_race_prefixed", "DEL_race_prefixed")
CONTROLS = ("CRC_control", "GET_control", "DEL_control")

# (name, function, old text, new text, cases of which at least one must go red).
# Each `old` must occur exactly once in that function's text.
MUTANTS = (
    ("recheck_dropped", "SD_ClaimOperandOrRefuse",
     "if (!rooted && gSdDirGeneration != dirGenAtResolve) {",
     "if (0) {",
     RACE),
    ("recheck_before_the_claim", "SD_ClaimOperandOrRefuse",
     "    if (!SD_ClaimOrRefuse(context, cmd)) {\n        return false;\n    }\n"
     "    if (!rooted && gSdDirGeneration != dirGenAtResolve) {",
     "    if (!rooted && gSdDirGeneration != dirGenAtResolve) {\n"
     "        return false;\n    }\n"
     "    if (!SD_ClaimOrRefuse(context, cmd)) {\n        return false;\n    }\n"
     "    if (0) {",
     RACE),
    ("claim_not_released_on_refusal", "SD_ClaimOperandOrRefuse",
     "        sd_card_manager_ReleaseClaim();\n",
     "",
     RACE),
    ("rooted_not_exempt", "SD_ClaimOperandOrRefuse",
     "if (!rooted && gSdDirGeneration != dirGenAtResolve) {",
     "if (gSdDirGeneration != dirGenAtResolve) {",
     ("CRC_race_rooted", "GET_race_rooted", "DEL_race_rooted")),
    ("crc_claims_without_the_recheck", "SCPI_StorageSDCrcStart",
     'SD_ClaimOperandOrRefuse(context, "CRC", dirGen, rooted)',
     'SD_ClaimOrRefuse(context, "CRC")',
     ("CRC_race_prefixed",)),
    ("get_claims_without_the_recheck", "SCPI_StorageSDGetData",
     'SD_ClaimOperandOrRefuse(context, "GET", dirGen, rooted)',
     'SD_ClaimOrRefuse(context, "GET")',
     ("GET_race_prefixed",)),
    ("del_claims_without_the_recheck", "SCPI_StorageSDDelete",
     'SD_ClaimOperandOrRefuse(context, "DELete", dirGen, rooted)',
     'SD_ClaimOrRefuse(context, "DELete")',
     ("DEL_race_prefixed",)),
)


class Refused(Exception):
    """Could not build/apply something. Exit 2 -- never read as a pass."""


def read_rev(rev, rel):
    cp = subprocess.run(["git", "-C", REPO, "show", "%s:%s" % (rev, rel)],
                        capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("git show %s:%s failed: %s" % (rev, rel, cp.stderr.strip()))
    return cp.stdout


def read_live(rel):
    with open(os.path.join(REPO, rel), "r", encoding="utf-8",
              errors="strict") as fh:
        return fh.read()


def units(rev=None):
    """-> ({name: text}, operand_path_text) from the live tree or `rev`."""
    sd = read_rev(rev, SD_REL) if rev else read_live(SD_REL)
    mgr = read_rev(rev, MGR_REL) if rev else read_live(MGR_REL)
    funcs = {}
    for name in SD_FUNCS:
        body = hf.extract(sd, "x %s(" % name)
        if body is None:
            if name in OPTIONAL:
                continue
            raise Refused("no definition of %s" % name)
        funcs[name] = body
    op = hf.extract(mgr, "x %s(" % MGR_FUNC)
    if op is None:
        raise Refused("no definition of %s" % MGR_FUNC)
    return funcs, op


def render(funcs, op):
    with open(SCAFFOLD, "r", encoding="utf-8") as fh:
        text = fh.read()
    body = "\n\n".join(funcs[n] for n in SD_FUNCS if n in funcs)
    for ph, val in (("/*@@FUNCS@@*/", body), ("/*@@OPERAND_PATH@@*/", op)):
        if text.count(ph) != 1:
            raise Refused("scaffold placeholder %s not found exactly once" % ph)
        text = text.replace(ph, val)
    return text


def compile_run(text, workdir, tag):
    src = os.path.join(workdir, "t1777_%s.c" % tag)
    exe = os.path.join(workdir, "t1777_%s" % tag)
    with open(src, "w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    cc = os.environ.get("CC", "gcc")
    # -Werror=unused-function as tests/host/Makefile: a TEST never RUN() fails.
    cmd = [cc, "-std=c11", "-O0", "-g", "-Werror=unused-function",
           "-I", HERE, "-o", exe, src]
    if tag != "base":
        cmd.insert(1, "-w")
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed (%s):\n%s" % (tag, cp.stderr[-3000:]))
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=30)
    return rp.returncode, rp.stdout, exe


def verdicts(out):
    """-> {case: 'OK'|'FAIL'} parsed from the framework's RUN lines."""
    got = {}
    for m in re.finditer(r"^\[( OK |FAIL)\] (\w+)$", out, re.M):
        got[m.group(2)] = m.group(1).strip()
    return got


def must_fail_on(rev):
    funcs, op = units(rev)
    if "SD_ClaimOperandOrRefuse" in funcs:
        print("note: %s already has SD_ClaimOperandOrRefuse" % rev)
    with tempfile.TemporaryDirectory(prefix="t1777_") as wd:
        rc, out, _ = compile_run(render(funcs, op), wd, "rev")
    sys.stdout.write(out)
    v = verdicts(out)
    missing = [c for c in CONTROLS + RACE if c not in v]
    if missing:
        raise Refused("cases not run at %s: %s" % (rev, missing))
    bad_controls = [c for c in CONTROLS if v[c] != "OK"]
    not_red = [c for c in RACE if v[c] != "FAIL"]
    if bad_controls or not_red:
        print("NOT REPRODUCED at %s: controls red %s, race cases green %s"
              % (rev, bad_controls, not_red))
        return 1
    print("REPRODUCED at %s: every control green, every race case red" % rev)
    return 0


def main(argv):
    if "--must-fail-on" in argv:
        return must_fail_on(argv[argv.index("--must-fail-on") + 1])
    out_exe = None
    if "--out" in argv:
        out_exe = os.path.abspath(argv[argv.index("--out") + 1])
        # Never leave a stale passing binary for make to treat as up to date.
        if os.path.lexists(out_exe):
            os.remove(out_exe)
    funcs, op = units()
    if "SD_ClaimOperandOrRefuse" not in funcs:
        raise Refused("no definition of SD_ClaimOperandOrRefuse")
    with tempfile.TemporaryDirectory(prefix="t1777_") as wd:
        rc, out, base_exe = compile_run(render(funcs, op), wd, "base")
        sys.stdout.write(out if rc != 0 else "")
        print("baseline: %s" % (out.strip().splitlines() or ["(no output)"])[-1])
        if rc != 0:
            print("BASELINE FAILED")
            return 1
        survived = []
        for name, fn, old, new, cases in MUTANTS:
            text = funcs[fn]
            if text.count(old) != 1:
                raise Refused("mutant %s: text found %d times in %s, need 1"
                              % (name, text.count(old), fn))
            mutated = dict(funcs)
            mutated[fn] = text.replace(old, new)
            rc, out, _ = compile_run(render(mutated, op), wd, "m")
            v = verdicts(out)
            red = [c for c in cases if v.get(c) == "FAIL"]
            killed = rc != 0 and bool(red)
            print("  mutant %-36s -> %s%s" % (
                name, "killed" if killed else "SURVIVED",
                " (%s)" % ", ".join(red) if killed else ""))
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
