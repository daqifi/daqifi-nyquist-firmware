#!/usr/bin/env python3
"""Every firmware file a host-test target READS must be in BOTH host-tests.yml
path filters -- otherwise the test that guards it never runs for it.

WHY THIS EXISTS. The same blind spot appeared in THREE artifacts written at
different times, each listing JSON_Encoder.c and omitting csv_encoder.c:

  the CODE       csv_encoder.c's oversize eviction did not book its own loss
  the PIN        $(BIN970)'s self-report check enumerated JSON_ENC_SRC and
                 NANOPB_ENC_SRC and not CSV
  the CI FILTER  both path filters listed JSON_Encoder.c and not csv_encoder.c

They were not independent: all three were written from one mental model of
which encoders matter, so the omission and the defect had a common cause. Three
hand-written enumerations agreed with each other and with nothing else.

So this derives the list MECHANICALLY from the Makefile's own text -- the one
list that is not written from the blind spot -- and fails the build when a file
the host tests read is missing from a filter. The failure is LOUD and
co-located with the thing that caused it: adding a firmware source to a target
is what trips it.

REACHABILITY, which is the whole point and was the #991 round-2 finding: this
check is useless if it cannot run when it matters. It can. Both filters include
'tests/host/**' and '.github/workflows/host-tests.yml', and adding a firmware
reference to a host-test target means editing the Makefile under tests/host/ --
so the edit that creates the gap is itself in the filters that trigger this.

WHAT IT DOES NOT CHECK: that the filters contain nothing superfluous (a stale
entry is harmless), that a referenced file exists, or anything about the push
and pull_request filters agreeing with each other beyond covering this set.
"""
import os
import re
import sys

MAKEFILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "Makefile")
WORKFLOW = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "..", "..", ".github", "workflows", "host-tests.yml")

# `../../firmware/src/...` is how every host-test target names a firmware file,
# whether through a variable definition or inline in a recipe. Both forms are
# the same evidence: the Makefile text mentions the path.
REF = re.compile(r"\.\./\.\./(firmware/src/[A-Za-z0-9_./-]+\.(?:c|h))")
# #1767: a DIRECTORY reference (an -I root, or the tree a `grep -r` scans) reads
# every source file under it, so each of those must be covered too. A recursive
# grep over firmware/src was missed exactly this way: third_party/ and
# libraries/ were in neither filter, so a PR touching only them skipped it.
DIR_REF = re.compile(r"\.\./\.\./(firmware/src(?:/[A-Za-z0-9_.-]+)*)/?(?=[\s'\")]|$)",
                     re.M)
REPO = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
ENTRY = re.compile(r"^\s*-\s*'([^']+)'", re.M)


def _sources_under(rel_dir):
    out = []
    for dirpath, _dirs, names in os.walk(os.path.join(REPO, rel_dir)):
        for n in names:
            if n.endswith((".c", ".h")):
                out.append(os.path.relpath(os.path.join(dirpath, n),
                                           REPO).replace(os.sep, "/"))
    return out


def referenced(makefile_text, lister=_sources_under):
    """Every firmware .c/.h the Makefile reads: those it names, and every one
    under a directory it names (`lister` enumerates a directory; injectable for
    the self-test)."""
    found = set(REF.findall(makefile_text))
    for d in set(DIR_REF.findall(makefile_text)):
        if not d.endswith((".c", ".h")):
            found.update(lister(d))
            # ...and the files a later PR adds there, in a new subdirectory too:
            # covering only today's files let a new directory skip the job.
            found.add(d + "/new_subdirectory/new.h")
    return sorted(found)


def filters(workflow_text):
    """(pull_request entries, push entries). Split on the two trigger keys
    rather than parsing YAML, so this needs no dependency in CI."""
    pr_at = workflow_text.index("pull_request:")
    push_at = workflow_text.index("push:", pr_at)
    return (ENTRY.findall(workflow_text[pr_at:push_at]),
            ENTRY.findall(workflow_text[push_at:]))


def _glob_re(pat):
    """A path-filter pattern as GitHub reads it: `*` stops at a `/`,
    `**` crosses it. (No entry uses `?`, which GitHub reads differently.)
    #1767: fnmatch lets `*` cross `/`, so the entry
    'firmware/src/*.c' was taken to cover firmware/src/third_party/zlib/*.c,
    which GitHub does not, and the gap could not be seen."""
    out, i = [], 0
    while i < len(pat):
        if pat.startswith("**/", i):
            out.append("(?:.*/)?"); i += 3
        elif pat.startswith("**", i):
            out.append(".*"); i += 2
        elif pat[i] == "*":
            out.append("[^/]*"); i += 1
        elif pat[i] == "?":
            out.append("[^/]"); i += 1
        else:
            out.append(re.escape(pat[i])); i += 1
    return re.compile("".join(out) + r"\Z")


def uncovered(paths, patterns):
    rx = [_glob_re(pat) for pat in patterns]
    return [p for p in paths if not any(r.match(p) for r in rx)]


def self_test():
    """Both directions, because a checker that cannot FAIL is not a checker."""
    checks = 0

    def ck(label, got, want):
        nonlocal checks
        checks += 1
        if got != want:
            print("  self-test FAIL: %s: got %r want %r" % (label, got, want))
            sys.exit(1)

    mk = "  $(CC) -o x ../../firmware/src/services/csv_encoder.c\n" \
         "SRC := ../../firmware/src/Util/CRC32.c\n"
    ck("both reference forms are found -- a variable and an inline recipe",
       referenced(mk),
       ["firmware/src/Util/CRC32.c", "firmware/src/services/csv_encoder.c"])

    wf = ("on:\n  pull_request:\n    paths:\n"
          "      - 'firmware/src/Util/CRC32.c'\n"
          "  push:\n    paths:\n"
          "      - 'firmware/src/Util/CRC32.c'\n"
          "      - 'firmware/src/services/csv_encoder.c'\n")
    pr, push = filters(wf)
    ck("the two filter blocks are read separately", (len(pr), len(push)), (1, 2))
    # POSITIVE CONTROL: the real defect shape -- present in push, absent in PR.
    ck("a file missing from ONE filter is reported",
       uncovered(referenced(mk), pr), ["firmware/src/services/csv_encoder.c"])
    ck("...and is NOT reported against the filter that has it",
       uncovered(referenced(mk), push), [])
    # a glob must cover its members, or every header would be a false alarm
    ck("a glob entry covers matching paths",
       uncovered(["firmware/src/services/a.h"], ["firmware/src/services/*.h"]),
       [])
    # #1767: GitHub's `*` does not cross `/`; `**` does.
    ck("a single star does not reach into a subdirectory",
       uncovered(["firmware/src/third_party/z/a.c"], ["firmware/src/*.c"]),
       ["firmware/src/third_party/z/a.c"])
    ck("...a double star does",
       uncovered(["firmware/src/third_party/z/a.c"],
                 ["firmware/src/third_party/**"]), [])
    # #1767: a directory the Makefile scans reads every file under it.
    tree = {"firmware/src": ["firmware/src/main.c",
                             "firmware/src/third_party/x/y.h"]}
    mkd = "\t@! grep -rEn --include='*.[ch]' 'pat' ../../firmware/src\n"
    ck("a directory reference reads every source file under it",
       referenced(mkd, lister=lambda d: tree.get(d, [])),
       ["firmware/src/main.c", "firmware/src/new_subdirectory/new.h",
        "firmware/src/third_party/x/y.h"])
    ck("...so a vendor file under it that no filter covers is reported",
       uncovered(referenced(mkd, lister=lambda d: tree.get(d, [])),
                 ["firmware/src/*.c"]),
       ["firmware/src/new_subdirectory/new.h", "firmware/src/third_party/x/y.h"])
    ck("...and a filter listing only today's subdirectories misses a new one (#1767)",
       uncovered(referenced(mkd, lister=lambda d: tree.get(d, [])),
                 ["firmware/src/*.c", "firmware/src/third_party/**"]),
       ["firmware/src/new_subdirectory/new.h"])
    ck("...which firmware/src/** covers",
       uncovered(referenced(mkd, lister=lambda d: tree.get(d, [])),
                 ["firmware/src/**"]), [])
    ck("...an -I root and a trailing slash are directory references too",
       referenced("CFLAGS += -I../../firmware/src/HAL/ -I../../firmware/src\n",
                  lister=lambda d: [d + "/k.h"]),
       ["firmware/src/HAL/k.h", "firmware/src/HAL/new_subdirectory/new.h",
        "firmware/src/k.h", "firmware/src/new_subdirectory/new.h"])
    ck("...and a file reference is not mistaken for a directory",
       referenced("SRC := ../../firmware/src/Util/CRC32.c\n",
                  lister=lambda d: [d + "/WRONG.h"]),
       ["firmware/src/Util/CRC32.c"])
    print("  self-test: %d/%d checks passed" % (checks, checks))


def main():
    if "--self-test" in sys.argv:
        self_test()
        return 0
    mk = open(MAKEFILE, encoding="utf-8").read()
    wf = open(WORKFLOW, encoding="utf-8").read()
    paths = referenced(mk)
    pr, push = filters(wf)
    bad_pr, bad_push = uncovered(paths, pr), uncovered(paths, push)
    if not bad_pr and not bad_push:
        print("OK: all %d firmware file(s) the host tests read are covered by "
              "both host-tests.yml path filters (%d / %d entries)."
              % (len(paths), len(pr), len(push)))
        return 0
    print("ERROR: a host-test target reads a firmware file that is NOT in a")
    print("       host-tests.yml path filter, so a change to that file does")
    print("       NOT trigger the job -- the check guarding it never runs.")
    print("       A GREEN GATE CONSTRAINS ONLY WHAT THE GATE RUNS.")
    for label, miss in (("pull_request", bad_pr), ("push", bad_push)):
        for p in miss:
            print("       missing from %-12s %s" % (label, p))
    print("       Add the path to BOTH filters. Do not hand-enumerate the set:")
    print("       this list is derived from the Makefile's own references,")
    print("       which is the one list not written from the same blind spot")
    print("       that produced the gap (#970 / PR #991 round-2 audit).")
    return 1


if __name__ == "__main__":
    sys.exit(main())
