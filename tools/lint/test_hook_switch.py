#!/usr/bin/env python3
"""#1486: the test-hook switches are tested only as `#if HOOK_X()`.

Util/TestHooks.h declares one function-style macro per hook family. The call
form is the point: in a file that forgot the #include, `#if HOOK_X()` is a
compile error, while `#if HOOK_X`, `#ifdef HOOK_X` and `defined(HOOK_X)` all
compile and quietly drop the hook. Testing the -D names directly
(DAQIFI_TEST_HOOKS, DAQIFI_HOOK_*) has the same fault, so only TestHooks.h may
do that, or define either kind of name.

    python3 tools/lint/test_hook_switch.py [ROOT]      # default firmware/src
    python3 tools/lint/test_hook_switch.py --self-test
Exit codes: 0 clean, 1 findings, 2 cannot run.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2] / "firmware" / "src"
HEADER = "Util/TestHooks.h"

_TOKENS = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|'
                     r'/\*.*?\*/', re.S)
_DIRECTIVE = re.compile(r"^[ \t]*(?:#|%:)[ \t]*(\w+)([^\n]*)", re.M)
_CONDITIONS = {"if", "elif", "ifdef", "ifndef", "elifdef", "elifndef"}
_SWITCH = re.compile(r"\bHOOK_\w+")
_RAW = re.compile(r"\bDAQIFI_(?:TEST_HOOKS|HOOK_\w+)")


def _plain(text):
    """`text` with splices joined and comments blanked, lines kept."""
    text = text.replace("\r\n", "\n")
    # A joined line keeps its newlines after it, so later line numbers hold.
    out, held = [], 0
    for line in text.split("\n"):
        if re.search(r"\\[ \t]*$", line):
            out.append(re.sub(r"\\[ \t]*$", "", line))
            held += 1
            continue
        out.append(line + "\n" * (held + 1))
        held = 0
    # A comment is one space to the compiler, so a directive goes on after a
    # comment that spans lines. Its newlines (held as NUL) also move to the end
    # of the line it finishes on.
    text = _TOKENS.sub(lambda m: m.group(0) if m.group(0)[0] in "\"'" else
                       " " + "\0" * m.group(0).count("\n"),
                       "".join(out).replace("\0", " "))
    return "\n".join(ln.replace("\0", "") + "\n" * ln.count("\0")
                     for ln in text.split("\n"))


def _bare(rest):
    """The HOOK_X in `rest` that are not called, or are inside defined."""
    return [s.group(0) for s in _SWITCH.finditer(rest)
            if re.search(r"\bdefined\s*\(?\s*$", rest[:s.start()]) or
            not re.match(r"\s*\(\s*\)", rest[s.end():])]


def findings(text):
    """[(line, message)] for one file other than TestHooks.h."""
    plain, out = _plain(text), []

    def add(m, msg):
        out.append((plain.count("\n", 0, m.start()) + 1, msg))
    for m in _DIRECTIVE.finditer(plain):
        word, rest = m.group(1), m.group(2)
        if word in ("define", "undef"):
            n = re.match(r"\s*(\w+)", rest)
            if n and (_SWITCH.fullmatch(n.group(1)) or
                      _RAW.fullmatch(n.group(1))):
                add(m, "#%s %s: only %s may do that"
                    % (word, n.group(1), HEADER))
            elif n and (_bare(rest[n.end():]) or _RAW.search(rest[n.end():])):
                add(m, "#%s%s: an #if on this alias can be silently off; call "
                    "the HOOK_X() itself" % (word, rest.rstrip()))
            continue
        if word not in _CONDITIONS:
            continue
        for n in _RAW.findall(rest):
            add(m, "#%s tests %s directly, which is silently off where %s is "
                "not included; test its HOOK_X()" % (word, n, HEADER))
        for name in (_bare(rest) if word in ("if", "elif") else
                     _SWITCH.findall(rest)):
            add(m, "#%s%s: write `#if %s()`; any other form compiles, with "
                "the hook off, where %s is not included"
                % (word, rest.rstrip(), name, HEADER))
    return out


def check(root):
    """[(path, line, message)], number of files read."""
    out, n = [], 0
    for f in sorted(root.rglob("*")):
        if f.suffix not in (".c", ".h") or not f.is_file():
            continue
        n += 1
        rel = f.relative_to(root).as_posix()
        if rel != HEADER:
            text = f.read_text(encoding="utf-8", errors="replace")
            out += [(rel, ln, msg) for ln, msg in findings(text)]
    return out, n


def self_test():
    fails = 0
    bad = {
        "a plain #if": "#if HOOK_X\n",
        "a plain #elif": "#if A\n#elif HOOK_X\n",
        "#ifdef": "#ifdef HOOK_X\n",
        "#ifndef": "#ifndef HOOK_X\n",
        "#elifdef": "#if A\n#elifdef HOOK_X\n",
        "defined()": "#if defined(HOOK_X)\n",
        "defined without parentheses": "#if defined HOOK_X\n",
        "a call inside defined": "#if defined(HOOK_X())\n",
        "one good and one bad": "#if HOOK_X() && !HOOK_Y\n",
        "a negated name": "#if !HOOK_X\n",
        "a spliced directive": "#if \\\n HOOK_X\n",
        "a split keyword": "#if\\\ndef HOOK_X\n",
        "a digraph": "%:ifdef HOOK_X\n",
        "a comment in the way": "# /* x */ ifdef HOOK_X\n",
        "a comment over two lines": "#if /* x\n */ HOOK_X\n",
        "two comments over lines": "#if /* x\n */ A /*\n\n*/ && HOOK_X\n",
        "a comment over a splice": "#if /* x \\\n y\n */ HOOK_X\n",
        "an alias of the name": "#define MINE HOOK_X\n",
        "an alias of a -D name": "#define MINE (DAQIFI_HOOK_X)\n",
        "a call over two lines by comment, then a bare name":
            "#if HOOK_X() /*\n*/ && HOOK_Y\n",
        "the master switch": "#if DAQIFI_TEST_HOOKS\n",
        "a family's own -D name": "#ifdef DAQIFI_HOOK_X\n",
        "a local #define": "#define HOOK_X() 1\n",
        "an #undef": "#undef DAQIFI_HOOK_X\n",
    }
    good = {
        "the call form": "#if HOOK_X()\n#endif\n",
        "spaces in the call": "#if HOOK_X ( )\n",
        "negated and combined": "#if !HOOK_X() || HOOK_Y()\n",
        "#elif with the call": "#if A\n#elif HOOK_X()\n",
        "the call after a comment over two lines":
            "#if /* x\n */ HOOK_X()\n",
        "an alias of the call": "#define MINE HOOK_X()\n",
        "a line comment": "// #ifdef HOOK_X\n",
        "a block comment": "/*\n#ifdef HOOK_X\n*/\n",
        "a string": 'const char *s = "#ifdef HOOK_X";\n',
        "another macro's name": "#ifdef CRASH_RECORD_TEST_HOOK\n"
                                "#if configUSE_IDLE_HOOK\n",
        "C code": "int n = HOOK_X() ? 1 : 0;\n",
    }
    for want, cases in ((True, bad), (False, good)):
        for name, text in cases.items():
            ok = bool(findings(text)) == want
            fails += not ok
            print("%s  %s: %s" % ("PASS" if ok else "FAIL",
                                  "refused" if want else "allowed", name))
    for name, got, want in (
            ("the line after a splice",
             [x[0] for x in findings("a \\\n b\n#ifdef HOOK_X\n")], [3]),
            ("the line after a comment",
             [x[0] for x in findings("/*\n\n*/\n#ifdef HOOK_X\n")], [4]),
            ("the line after a comment inside a directive",
             [x[0] for x in findings("#if A /*\n\n*/\n#ifdef HOOK_X\n")],
             [4])):
        ok = got == want
        fails += not ok
        print("%s  %s is numbered right %s" % ("PASS" if ok else "FAIL", name,
                                               "" if ok else got))
    print("--self-test: %s (%d failed)" % ("FAIL" if fails else "PASS", fails))
    return 1 if fails else 0


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    if len(argv) > 1 or argv[:1] and argv[0].startswith("-"):
        print(__doc__, file=sys.stderr)
        return 2
    root = Path(argv[0]) if argv else ROOT
    if not (root / HEADER).is_file():
        print("REFUSED: %s has no %s" % (root, HEADER), file=sys.stderr)
        return 2
    out, n = check(root)
    for rel, line, msg in out:
        print("%s:%d: %s" % (rel, line, msg))
    print("%s: %d files, %d finding(s)" % ("FAIL" if out else "OK", n,
                                           len(out)))
    return 1 if out else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
