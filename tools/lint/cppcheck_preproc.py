#!/usr/bin/env python3
"""Fail the cppcheck gate on any `#error` cppcheck reaches (#1309 Phase 2).

Usage: cppcheck_preproc.py --allow ALLOW DETECTED IN OUT
       cppcheck_preproc.py --self-test

When a translation unit reaches an `#error`, cppcheck reports
`preprocessorErrorDirective` and DROPS that preprocessor configuration; when it
was the only configuration, the file is not analysed at all. Until #1309 a
whole-file suppression of exactly that id, on FreeRTOS's portmacro.h, made every
FreeRTOS-including file silently unanalysed.

DETECTED is the output of a separate cppcheck pass that cppcheck.sh runs with
the gate's preprocessor flags (-I/-D/-U...) and NOTHING ELSE: no suppression
list, no --suppress, no --inline-suppr. cppcheck accepts suppression ids with
globs (`preprocessor*`, `*:file`) and in-source comments, so a check that reads
suppression text can always be outspelled; a pass that takes no suppressions
cannot be.

- every `[preprocessorErrorDirective]` line in DETECTED must match a `file:line`
  entry in ALLOW, which carries its reason in a comment directly above it; one
  that does not FAILS;
- an ALLOW entry that DETECTED does not report FAILS (no stale waiver left to
  re-bless a future #error at the same place).

IN is the gate's own (suppressed) output; OUT is IN without the allowlisted
`#error` lines, so the baseline never carries them.

Exit: 0 clean, 1 a finding above, 2 usage/IO error.
"""
import re
import sys

ID = "preprocessorErrorDirective"
_FINDING = re.compile(r"^(?P<file>.*?):(?P<line>\d+):\d+: \w+: .*\[(?P<id>\w+)\]\s*$")


def read_allow(lines):
    """({'file:line': reason}, problems) from allowlist text.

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


def _key(line):
    """'file:line' for a preprocessorErrorDirective finding, else None."""
    m = _FINDING.match(line)
    if not m or m.group("id") != ID:
        return None
    return "%s:%s" % (m.group("file"), m.group("line"))


def check(detected, found, allow_lines):
    """(kept findings, problems)."""
    allow, problems = read_allow(allow_lines)
    fired = set()
    for l in detected:
        key = _key(l)
        if key is None:
            continue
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
    kept = [l for l in found if _key(l) not in allow]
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

    k, p = check([], [other], [])
    ck("no #error: clean, output unchanged", not p and k == [other], p)
    k, p = check([err], [other, err], [])
    ck("an un-allowlisted #error fails", len(p) == 1 and "did NOT" in p[0], p)
    k, p = check([err], [other], [])
    ck("an #error the gate's own pass suppressed still fails (it is read "
       "from the suppression-free pass)", len(p) == 1 and "did NOT" in p[0], p)
    k, p = check([err], [other, err], good)
    ck("an allowlisted #error passes and leaves the output", not p and
       k == [other], (k, p))
    k, p = check([], [other], good)
    ck("a stale allowlist entry fails", any("no longer fires" in x for x in p), p)
    k, p = check([], [other, err], good)
    ck("an entry the suppression-free pass does not report is stale, even if "
       "the gate's output has it", any("no longer fires" in x for x in p), p)
    k, p = check([err], [err], ["inc/port.h:150"])
    ck("an entry with no reason fails (and does not waive)",
       any("no reason" in x for x in p) and any("did NOT" in x for x in p), p)
    k, p = check([err], [err], ["# r", "inc/port.h:150", "inc/port.h:151"])
    ck("one comment authorises one entry",
       any("151 has no reason" in x for x in p), p)
    k, p = check([err], [err], ["# r", "inc/port.h"])
    ck("a whole-file entry is refused (file:line only)",
       any("is not `path:LINE`" in x for x in p), p)
    k, p = check([err], [err], good + ["", "# again", "inc/port.h:150"])
    ck("a duplicate entry fails", any("listed twice" in x for x in p), p)

    print("--self-test: %s (%d failed)" % ("FAIL" if fails else "PASS",
                                          len(fails)))
    return 1 if fails else 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    if len(argv) != 5 or argv[0] != "--allow":
        print(__doc__, file=sys.stderr)
        return 2
    allow_path, det_path, in_path, out_path = argv[1:]
    try:
        allow = _lines(allow_path)
        detected = [l for l in _lines(det_path) if l.strip()]
        found = [l for l in _lines(in_path) if l.strip()]
    except OSError as exc:
        print("cppcheck_preproc.py: %s" % exc, file=sys.stderr)
        return 2
    kept, problems = check(detected, found, allow)
    with open(out_path, "w", encoding="utf-8") as f:
        f.writelines(l + "\n" for l in kept)
    for p in problems:
        print("::error::%s" % p, file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
