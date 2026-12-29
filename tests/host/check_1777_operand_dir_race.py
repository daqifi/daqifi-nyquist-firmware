#!/usr/bin/env python3
"""fw#1777: SD:GET, SD:CRC and SD:DELete against an SD:DIRectory that moves
between the operand's resolution and the claim. Runs the REAL handler text.

Extracts, VERBATIM (`hash_function.py`'s extractor, as check_1160/1265 do):
  SCPIStorageSD.c    SD_StripConfiguredDir, SD_ResolveOperand, SD_ClaimOrRefuse,
                     SD_RefuseIfDirMoved, SCPI_StorageSDCrcStart,
                     SCPI_StorageSDGetData, SCPI_StorageSDDelete
  sd_card_manager.c  sd_OperandPath (the join the SD task opens)
splices them into `test_1777_operand_dir_race.scaffold.c`, compiles and RUNS
it, then does the same for each MUTANT and requires the NAMED case to go red.
The scaffold's TryClaim stand-in performs the other transport's SD:DIRectory
write just before it grants the claim, so the race is deterministic; see its
header for what that does and does not establish.

It also pins the REVERSE direction (a TCP SD:DIRectory preempted by a USB
GET/CRC/DELete) on the setter's text: the NameStageBusy check, the directory
write and the gSdDirGeneration bump in that order inside ONE critical section,
with two mutants of that order that must be caught. A pin of text, not a run.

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
            "SD_RefuseIfDirMoved", "SCPI_StorageSDCrcStart",
            "SCPI_StorageSDGetData", "SCPI_StorageSDDelete")
# Absent before #1777; the handlers there do not call it.
OPTIONAL = ("SD_RefuseIfDirMoved",)
MGR_FUNC = "sd_OperandPath"

RACE = ("CRC_race_prefixed", "GET_race_prefixed", "DEL_race_prefixed")
CONTROLS = ("CRC_control", "GET_control", "DEL_control")

# (name, function, old text, new text, cases of which at least one must go red).
# Each `old` must occur exactly once in that function's text.
MUTANTS = (
    ("recheck_dropped", "SD_RefuseIfDirMoved",
     "if (exempt || gSdDirGeneration == dirGenAtResolve) {",
     "if (1) {",
     RACE),
    ("claim_not_released_on_refusal", "SD_RefuseIfDirMoved",
     "    sd_card_manager_ReleaseClaim();\n",
     "",
     RACE),
    ("rooted_not_exempt", "SD_RefuseIfDirMoved",
     "if (exempt || gSdDirGeneration == dirGenAtResolve) {",
     "if (gSdDirGeneration == dirGenAtResolve) {",
     ("CRC_race_rooted", "GET_race_rooted", "DEL_race_rooted")),
    ("del_recheck_before_the_claim", "SCPI_StorageSDDelete",
     '    if (!SD_ClaimOrRefuse(context, "DELete")) {\n'
     '        result = SCPI_RES_ERR;\n        goto __exit_point;\n    }\n'
     '    if (SD_RefuseIfDirMoved(context, "DELete", dirGen, rooted, false)) {',
     '    if (SD_RefuseIfDirMoved(context, "DELete", dirGen, rooted, false)) {\n'
     '        result = SCPI_RES_ERR;\n        goto __exit_point;\n    }\n'
     '    if (!SD_ClaimOrRefuse(context, "DELete")) {',
     ("DEL_race_prefixed",)),
    ("crc_refusal_keeps_the_stale_crc", "SCPI_StorageSDCrcStart",
     'SD_RefuseIfDirMoved(context, "CRC", dirGen, rooted, true)',
     'SD_RefuseIfDirMoved(context, "CRC", dirGen, rooted, false)',
     ("CRC_race_prefixed", "CRC_race_bare")),
    ("invalidate_after_the_release", "SD_RefuseIfDirMoved",
     "    if (invalidateCrc) {\n        sd_card_manager_InvalidateCrcResult();\n    }\n"
     "    sd_card_manager_ReleaseClaim();\n",
     "    sd_card_manager_ReleaseClaim();\n"
     "    if (invalidateCrc) {\n        sd_card_manager_InvalidateCrcResult();\n    }\n",
     ("CRC_race_prefixed", "CRC_race_bare")),
    ("get_refusal_drops_a_good_crc", "SCPI_StorageSDGetData",
     'SD_RefuseIfDirMoved(context, "GET", dirGen, rooted || noOperand, false)',
     'SD_RefuseIfDirMoved(context, "GET", dirGen, rooted || noOperand, true)',
     ("GET_race_prefixed", "GET_race_bare")),
    ("get_no_operand_not_exempt", "SCPI_StorageSDGetData",
     'SD_RefuseIfDirMoved(context, "GET", dirGen, rooted || noOperand, false)',
     'SD_RefuseIfDirMoved(context, "GET", dirGen, rooted, false)',
     ("GET_no_operand_race",)),
    ("crc_skips_the_recheck", "SCPI_StorageSDCrcStart",
     'if (SD_RefuseIfDirMoved(context, "CRC", dirGen, rooted, true)) {',
     'if (0) {',
     ("CRC_race_prefixed",)),
    ("get_skips_the_recheck", "SCPI_StorageSDGetData",
     'if (SD_RefuseIfDirMoved(context, "GET", dirGen, rooted || noOperand, false)) {',
     'if (0) {',
     ("GET_race_prefixed",)),
    ("del_skips_the_recheck", "SCPI_StorageSDDelete",
     'if (SD_RefuseIfDirMoved(context, "DELete", dirGen, rooted, false)) {',
     'if (0) {',
     ("DEL_race_prefixed",)),
)


# The reverse direction: a TCP SD:DIRectory preempted by a USB GET/CRC/DELete.
# It is closed only because the setter checks NameStageBusy, writes the
# directory and bumps the generation inside ONE critical section, so a claim
# taken in between is impossible and a claim taken before is seen. Pinned in
# order on the setter's comment-stripped text (hash_function.hashed_code).
SETTER = "SCPI_StorageSDDirectorySet"
SETTER_ORDER = ("taskENTER_CRITICAL();",
                "busy = sd_card_manager_NameStageBusy();",
                "memcpy(pSDCardRuntimeConfig->directory, pBuff, pathLen);",
                "gSdDirGeneration++;",
                "taskEXIT_CRITICAL();")
SETTER_MUTANTS = (
    ("bump_after_the_critical_section",
     "gSdDirGeneration++;", "", "taskEXIT_CRITICAL();",
     "taskEXIT_CRITICAL(); gSdDirGeneration++;"),
    ("busy_check_before_the_critical_section",
     "taskENTER_CRITICAL(); busy = sd_card_manager_NameStageBusy();",
     "busy = sd_card_manager_NameStageBusy(); taskENTER_CRITICAL();",
     None, None),
)


def setter_problem(code):
    """None when SETTER_ORDER occurs in order with no critical-section exit
    before the bump, else why not. `code` is hashed_code(setter)."""
    pos, at = 0, []
    for tok in SETTER_ORDER:
        i = code.find(tok, pos)
        if i < 0:
            return "%r not found after the previous step" % tok
        at.append(i)
        pos = i + len(tok)
    if "taskEXIT_CRITICAL();" in code[at[0]:at[3]]:
        return "the critical section closes before the generation bump"
    return None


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
    if "SD_RefuseIfDirMoved" in funcs:
        print("note: %s already has SD_RefuseIfDirMoved" % rev)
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
    if "SD_RefuseIfDirMoved" not in funcs:
        raise Refused("no definition of SD_RefuseIfDirMoved")
    setter = hf.extract(read_live(SD_REL), "x %s(" % SETTER)
    if setter is None:
        raise Refused("no definition of %s" % SETTER)
    code = hf.hashed_code(setter)
    why = setter_problem(code)
    if why:
        print("SETTER: %s: %s" % (SETTER, why))
        return 1
    for name, a, b, c, d in SETTER_MUTANTS:
        if code.count(a) != 1 or (c is not None and code.count(c) != 1):
            raise Refused("setter mutant %s: text not found exactly once" % name)
        m = code.replace(a, b)
        if c is not None:
            m = m.replace(c, d)
        caught = setter_problem(m) is not None
        print("  setter mutant %-36s -> %s" % (name, "killed" if caught
                                                else "SURVIVED"))
        if not caught:
            print("SURVIVING SETTER MUTANT: %s" % name)
            return 1
    print("setter: check, write and generation bump in one critical section")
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
