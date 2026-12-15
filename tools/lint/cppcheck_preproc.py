#!/usr/bin/env python3
"""Fail the cppcheck gate on any `#error` cppcheck hit (#1309 Phase 2).

Usage: cppcheck_preproc.py --allow ALLOW --suppress SUPPRESS --baseline BASELINE
                           --script SCRIPT IN OUT
       cppcheck_preproc.py --self-test

When a translation unit reaches an `#error`, cppcheck reports
`preprocessorErrorDirective` and DROPS that preprocessor configuration; when it
was the only configuration, the file is not analysed at all. Until #1309 a
whole-file suppression of exactly that id, on FreeRTOS's portmacro.h, made every
FreeRTOS-including file silently unanalysed. This guard makes the skip loud:

- every `[preprocessorErrorDirective]` line in IN must match a `file:line` entry
  in ALLOW, which carries its reason in a comment directly above it; one that
  does not FAILS, whatever the baseline holds;
- an ALLOW entry that no longer fires FAILS (no stale waivers to re-bless a
  future #error at the same place);
- the id may not be suppressed another way: an entry for it (or for `*`) in
  SUPPRESS, a `--suppress` of it in SCRIPT, or a record of it in BASELINE all
  FAIL, so the allowlist is the only door.

OUT is IN without the allowlisted lines, so the baseline never carries them.

Exit: 0 clean, 1 a finding above, 2 usage/IO error.
"""
import re
import sys

ID = "preprocessorErrorDirective"
_FINDING = re.compile(r"^(?P<file>.*?):(?P<line>\d+):\d+: \w+: .*\[(?P<id>\w+)\]\s*$")
_SCRIPT_SUPPRESS = re.compile(r"--suppress(?:=|\s+)['\"]?(?:\*|%s)\b" % ID)


def read_allow(lines):
    """{'file:line': reason} from allowlist text; problems for a bad entry.

    Each entry is `path:LINE` and needs a comment directly above it; a comment
    authorises exactly one entry (a blank line ends it)."""
    allow, problems, reason = {}, [], None
    for n, raw in enumerate(lines, 1):
        s = raw.strip()
        if not s:
            reason = None
            continue
        if s.startswith("#"):
            text = s.lstrip("#").strip()
            reason = (reason + " " + text) if reason else text
            continue
        if not re.fullmatch(r"\S+:\d+", s):
            problems.append("allowlist line %d: %r is not `path:LINE`" % (n, s))
        elif not reason:
            problems.append("allowlist line %d: %s has no reason comment "
                            "directly above it" % (n, s))
        elif s in allow:
            problems.append("allowlist line %d: %s is listed twice" % (n, s))
        else:
            allow[s] = reason
        reason = None
    return allow, problems


def suppress_problems(lines):
    out = []
    for n, raw in enumerate(lines, 1):
        s = raw.strip()
        if not s or s.startswith("#"):
            continue
        sid = s.split(":", 1)[0].strip()
        if sid in (ID, "*"):
            out.append("cppcheck-suppress.txt line %d suppresses %s (%r): "
                       "an #error drops the file from analysis, so it may only "
                       "be waived file:line in the allowlist, with a reason"
                       % (n, ID, s))
    return out


def script_problems(lines):
    return ["cppcheck.sh line %d suppresses %s on the command line: use the "
            "allowlist" % (n, ID)
            for n, l in enumerate(lines, 1)
            if not l.lstrip().startswith("#") and _SCRIPT_SUPPRESS.search(l)]


def baseline_problems(lines):
    return ["the baseline records a %s (%s): a baselined #error is a file "
            "silently dropped from analysis; use the allowlist" % (ID, l)
            for l in lines if l.rstrip().endswith("[%s]" % ID)]


def check(found, allow_lines, suppress_lines, script_lines, baseline_lines):
    """(kept findings, problems)."""
    allow, problems = read_allow(allow_lines)
    problems += suppress_problems(suppress_lines)
    problems += script_problems(script_lines)
    problems += baseline_problems(baseline_lines)
    kept, fired = [], set()
    for l in found:
        m = _FINDING.match(l)
        if not m or m.group("id") != ID:
            kept.append(l)
            continue
        key = "%s:%s" % (m.group("file"), m.group("line"))
        if key in allow:
            fired.add(key)
            continue
        problems.append("%s -- cppcheck reached an #error, so it did NOT "
                        "analyse that configuration of the file including "
                        "it. Pass the define the build passes (cppcheck.sh "
                        "COMMON), or waive %s in "
                        "tools/lint/cppcheck-preproc-allow.txt with a reason"
                        % (l, key))
    for key in sorted(set(allow) - fired):
        problems.append("allowlist entry %s no longer fires: remove it" % key)
    return kept, problems


def _lines(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return [l.rstrip("\r\n") for l in f]


def self_test():
    fails = []

    def ck(name, cond, detail=""):
        print("%s %s" % ("PASS" if cond else "FAIL", name))
        if not cond:
            fails.append(name)
            print("     ", detail)

    other = "a.c:3:1: style: x [variableScope]"
    err = ("inc/port.h:150:0: error: #error no FPU. [%s]" % ID)
    good = ["# FreeRTOS port guard: the build always sets the FPU define.",
            "inc/port.h:150"]

    k, p = check([other], [], [], [], [])
    ck("no #error: clean, output unchanged", not p and k == [other], p)
    k, p = check([other, err], [], [], [], [])
    ck("an un-allowlisted #error fails", len(p) == 1 and "did NOT" in p[0], p)
    k, p = check([other, err], good, [], [], [])
    ck("an allowlisted #error passes and leaves the output", not p and
       k == [other], (k, p))
    k, p = check([other], good, [], [], [])
    ck("a stale allowlist entry fails", any("no longer fires" in x for x in p), p)
    k, p = check([err], ["inc/port.h:150"], [], [], [])
    ck("an entry with no reason fails (and does not waive)",
       any("no reason" in x for x in p) and any("did NOT" in x for x in p), p)
    k, p = check([err], ["# r", "inc/port.h:150", "inc/port.h:151"], [], [], [])
    ck("one comment authorises one entry",
       any("151 has no reason" in x for x in p), p)
    k, p = check([err], ["# r", "inc/port.h"], [], [], [])
    ck("a whole-file entry is refused (file:line only)",
       any("is not `path:LINE`" in x for x in p), p)
    k, p = check([], [], ["%s:inc/port.h" % ID], [], [])
    ck("a cppcheck-suppress.txt entry for the id fails",
       any("may only be waived" in x for x in p), p)
    k, p = check([], [], ["*:inc/port.h"], [], [])
    ck("a `*` suppression fails too", any("may only be waived" in x for x in p), p)
    k, p = check([], [], ["# %s:inc/port.h" % ID, "unusedFunction"], [], [])
    ck("a commented-out suppression and other ids are fine", not p, p)
    k, p = check([], [], [], ["  --suppress=%s" % ID], [])
    ck("a --suppress of the id in cppcheck.sh fails",
       any("command line" in x for x in p), p)
    k, p = check([], [], [], ["  --suppress=missingIncludeSystem",
                              "# --suppress=%s in a comment" % ID], [])
    ck("other --suppress flags and comments are fine", not p, p)
    k, p = check([], [], [], [], [err])
    ck("a baselined #error fails", any("baseline records" in x for x in p), p)

    print("--self-test: %s (%d failed)" % ("FAIL" if fails else "PASS",
                                          len(fails)))
    return 1 if fails else 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    opts, pos, i = {}, [], 0
    while i < len(argv):
        a = argv[i]
        if a in ("--allow", "--suppress", "--baseline", "--script"):
            if i + 1 >= len(argv):
                print("cppcheck_preproc.py: %s needs a path" % a, file=sys.stderr)
                return 2
            opts[a] = argv[i + 1]
            i += 2
        else:
            pos.append(a)
            i += 1
    if len(pos) != 2 or len(opts) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    try:
        found = [l for l in _lines(pos[0]) if l.strip()]
        allow = _lines(opts["--allow"])
        sup = _lines(opts["--suppress"])
        script = _lines(opts["--script"])
        try:
            base = _lines(opts["--baseline"])
        except FileNotFoundError:
            base = []
    except OSError as exc:
        print("cppcheck_preproc.py: %s" % exc, file=sys.stderr)
        return 2
    kept, problems = check(found, allow, sup, script, base)
    with open(pos[1], "w", encoding="utf-8") as f:
        f.writelines(l + "\n" for l in kept)
    for p in problems:
        print("::error::%s" % p, file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
