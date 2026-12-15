#!/usr/bin/env python3
"""Fail if the SCPI command table and the wiki reference have drifted apart.

CLAUDE.md has said "When adding, modifying, or removing SCPI commands, ALWAYS
update the GitHub wiki SCPI reference page" for a long time. It was written
down and not enforced, and by 2026-08 the two had drifted in BOTH directions:

  * 37 shipped commands had no wiki entry at all -- including two entire
    families, `DIO:EVENt:*` and `DIO:COUNter:*`, that are registered, built,
    and reachable over SCPI today.
  * 11 documented commands were not registered, so following the wiki
    produced `-113 Undefined header`. Nine had their `.pattern` line
    commented out; two were a RENAME the wiki never followed
    (`SYSTem:DIOProbe:ASSign` -> `MODE` / `ROUTe`).

Both directions mislead, and the second is worse: a user who trusts the
reference gets an error from a command the page says exists.

WHY COMMENTS MUST BE STRIPPED FIRST
    `SCPIInterface.c` carries 16 commented-out `.pattern` entries. A naive
    regex over the raw file counts them as live, which during this audit
    produced three phantom "undocumented" commands -- including
    `SYSTem:NVMWrite` and `SYSTem:NVMErasePage`, raw-NVM operations that are
    deliberately NOT exposed. Documenting those would have invented a
    dangerous API. Block comments are stripped before line comments so a
    `//` inside a `/* */` cannot confuse the second pass.

WHY MATCHING ACCEPTS THE ABBREVIATED FORM
    The project's SCPI rule is that a command may be written with only the
    capitalised letters of each node (`SYSTem:DEVice:NAME` -> `SYST:DEV:NAME`),
    and the wiki legitimately uses either. Matching the full form alone
    reported `SYSTem:DIOProbe:MODE` missing while the page discussed
    `SYST:DIOP:...` two lines above. Both forms are accepted.

WHY A GHOST NEEDS THE WORDS, NOT AN ALLOWLIST
    A wiki row naming an unregistered command is allowed ONLY if the row also
    says NOT IMPLEMENTED. That keeps the rationale next to the claim -- OTG,
    for instance, is unregistered on purpose because the power system manages
    it automatically -- instead of hiding it in a separate file nobody reads
    next to the table they do.

HOUSE STYLE (#907) -- WHY TWO PROPERTIES, NOT THE THREE THE TICKET NAMED
    Every registered node must accept a short form of at least TWO
    characters (S1), and no two registered patterns may accept the same
    spelling (S2). Both are checked over the WHOLE live table, every run --
    see `style_violations` for the reasoning, including why a per-node
    "caps prefix is a genuine prefix" check is vacuous (it can never fail,
    `_short_form` is a prefix by construction) and why an upper bound on
    short-form length is deliberately not enforced (ten pre-existing,
    defect-free mnemonics -- BENCHmark, LOADFcal, TRANSparent, etc. -- would
    need allowlisting for no behavioural gain).

    NO DIFF-AWARE "new/changed rows only" MECHANISM. The scheduled weekly
    run against `main` (`.github/workflows/scpi-wiki-sync.yml`) has no PR
    diff to compare against, so a diff-aware gate would silently check
    nothing there -- the exact "gate that ran and established nothing"
    failure this repo has already hit twice (#863/#864, #899). Checking the
    whole table, like every other check in this file, has nothing to
    grandfather once the eight #907 patterns are fixed: `STYLE_ALLOWLIST`
    below is the complete list of pre-existing violators, all four of them
    the #324 legacy camelCase aliases, and it stays a short, named,
    understood set rather than growing invisibly.

    S3 (EXACT-DUPLICATE PATTERN STRINGS) -- ADDED after PR #1036's own
    adversarial audit found S1/S2 blind to it. `registered_patterns()`
    collapses all registrations into the `live` SET, so two rows whose
    `.pattern` string is byte-identical but whose callbacks differ become
    ONE set element -- S2's `spelling_owners` then sees a single owner for
    every spelling that pattern produces, and reports nothing, even though
    `findCommandHeader` (libscpi/src/parser.c:177) returns on the FIRST
    table match and the second row's callback is silently unreachable no
    matter what it does. S3 is checked on the RAW registration list, before
    that dedup, and needs no allowlist and no callback comparison -- the
    second row is dead regardless of what it would have done. See
    `duplicate_pattern_violations`.

    DOMAIN GUARD -- WHAT S1/S2/S3 DO NOT MODEL, REFUSED RATHER THAN
    SILENTLY MIS-READ. S1/S2/S3 above tokenize a pattern by splitting on
    ':' and treating every other character as an ordinary letter. libscpi
    does not: `matchPattern` (libraries/scpi/libscpi/src/utils.c:478)
    strips a trailing '#' repeat-count suffix and defers to
    `compareStrAndNum`, which ALSO accepts the spelling with that suffix
    omitted, and `matchCommand` expands a '[...]' optional node into
    multiple accepted spellings. A pattern using either construct --
    `SYSTem:DEVice:NAME#` or `SYSTem:DEVice[:NAME]` -- could collide with
    another registration at the PARSER, winning or losing in
    `findCommandHeader` by table order, while S1/S2/S3 print clean, because
    they would treat '#'/'['/']' as ordinary characters rather than the
    special syntax libscpi gives them. Found by PR #1036's own second
    adversarial audit round.

    Expanding '[...]' combinatorially, or modelling '#' plus
    `compareStrAndNum`, is a materially larger change than this fix, so
    `domain_violations` does neither: it REFUSES any live pattern outside
    the domain S1/S2/S3 actually reason about -- letters and digits, ':'
    separators, '?' only as the FINAL character, '*' only as the FIRST
    character -- failing the run loudly, with the offending pattern and
    construct named, rather than silently treating '#'/'['/']' as ordinary
    text. No allowlist, for the same reason S3 has none: there is no
    acceptable instance of a construct the checker cannot parse. Measured
    against the live table (294 registrations, 2026-09): the guard is a
    no-op there -- every registered pattern already stays inside the
    modelled domain.

ARGUMENTS (#1196) -- WHAT IS CHECKED, AND AGAINST WHAT
    A command's row must show every argument SCPI_MAXP says its callback can
    read, and each Example line must be ONE plain command: see `plain_use`.
    The check counts arguments. It does not know whether a value is valid,
    what an argument means, or whether the description is right.

    SCOPE: it guards against MISTAKES -- a forgotten argument, a typo, a
    commented-out half of a row, a stray `|`. It does not defend against
    someone hiding text on purpose. Text a reader cannot see is refused in
    the forms a mistake produces (`unseen_text`); cells are read as the page
    shows them (`as_shown`).

EXIT
    0 = in sync. 1 = drift, with each offending command named.
"""

import argparse
import glob
import html
import itertools
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
# Translation phase 2 (backslash-newline splicing) is done once, in cdef, for
# every lint that reads C text (#1066).
from cdef import line_comment_end, literal_end, splice  # noqa: E402

NOT_IMPLEMENTED_MARK = "not implemented"

# The #324 legacy camelCase aliases (CLAUDE.md "Stream-control namespace
# migration"). Each has a ONE-character short form ("S" -- `_short_form`
# truncates at the first lowercase letter, and only the leading capital
# survives), so all four fail S1. `StartStreamData` and `StopStreamData`
# additionally COLLIDE on the shared short form "SYST:S" (S2): both are
# registered (SCPIInterface.c, in that order), `findCommandHeader`
# (libscpi/src/parser.c:177) takes the FIRST match in table order, so
# "SYST:S" silently STARTS a stream rather than stopping one -- no -113, no
# error, just the wrong command. Hardware-reproduced 2026-09-11 (NQ1
# 7E2898F46200E8A7): SYST:S 1 with a channel enabled returned 0,"No error"
# and set STATus:OPERation:CONDition? bit 4 (Measuring). This is
# pre-existing, not introduced by #907, and is tracked as its own defect
# rather than fixed here -- #1035 (respelling any of the four changes which
# abbreviations existing client libraries can rely on, which needs a
# deprecation cycle -- see CLAUDE.md's "SCPI Abbreviation Rule" house-style
# note). Their canonical replacements
# (`SYST:STR:START`/`STOP`/`DATA?`, `SYST:USB:TRANS:MODE`) are unambiguous
# and are what new code should use.
STYLE_ALLOWLIST = frozenset({
    "SYSTem:StartStreamData",
    "SYSTem:StopStreamData",
    "SYSTem:StreamData?",
    "SYSTem:USB:SetTransparentMode",
})


# String literals are matched FIRST so a comment marker inside one is not
# mistaken for a comment, and a quote inside a comment cannot open a string.
# Both comment forms are then consumed whole, in one pass.
#
# The line-comment alternative additionally swallows any `\<newline>`
# sequence rather than stopping at it: C's translation phase 2 deletes a
# backslash immediately followed by a newline BEFORE phase 3 even recognises
# a comment, so a `//` comment ending in one continues onto the next
# physical line -- and can silently drop whatever code sits there (#976
# audit round 6, same defect this file's own docstring already names for
# `hash_function.py`, reached here through this file's SEPARATE comment
# stripper instead). Without this, an edit that deletes a claim-before-arm
# check via `// ... \` immediately above it passes `scpi_sd_arm_path.py`'s
# ordering lint clean, because that lint's preprocessing (this function)
# still hands the swallowed line to the census as live code.
_CODE_OR_COMMENT = re.compile(
    r'"(?:\\.|[^"\\])*"'      # string literal  -- kept
    r"|'(?:\\.|[^'\\])*'"     # char literal    -- kept
    r"|/\*.*?\*/"              # block comment   -- dropped
    r"|//(?:\\\n|[^\n])*",     # line comment (incl. spliced continuations) -- dropped
    re.S)

def strip_c_comments(text, spliced=False):
    """Remove C comments, leaving string and character literals intact.

    Single-pass rather than "strip block comments, then line comments". The
    two-pass form is wrong on a line comment that contains an opening block
    marker -- `// see /* note` -- where the first pass starts a block at that
    marker and deletes everything up to the next `*/`, taking real code with
    it. It is equally wrong about a comment marker inside a string literal.

    Neither case exists in SCPIInterface.c today (checked: zero occurrences,
    and both forms yield the same 292 patterns), so this is a guard against a
    future edit rather than a fix for a live miscount -- but a checker that
    silently loses commands the moment someone writes an ordinary comment is
    not worth having.

    A comment becomes a SPACE, not nothing. Deleting it GLUED the tokens on
    either side: `static bool/*x*/F(void)` came out as `static boolF(void)`,
    which is not a definition of anything, so `scpi_sd_arm_path.py` -- which
    strips before handing text to the shared matcher -- reported a function
    MISSING that `hash_function.py` found fine. Two callers disagreeing about
    what a definition looks like, arriving through a PREPROCESSING step rather
    than through the matcher (#976 audit, round 5). A space is what the
    compiler sees there, and it is what `cdef.mask()` already substitutes.

    A `//` comment does not necessarily end at the next newline. C's
    translation phase 2 deletes a backslash immediately followed by a
    newline BEFORE phase 3 recognises comments, so an ordinary line comment
    with a trailing backslash splices onto the next physical line and the
    comment -- and whatever it swallows -- continues there too.
    `scpi_sd_arm_path.py`'s own arm-refusal-ordering census runs on THIS
    function's output, so a claim check deleted this way (a comment placed
    just above it, ending in a backslash) previously passed that lint
    clean: the swallowed line was still handed to the census as live code
    (#976 audit round 6 -- the same defect this docstring already names
    for `hash_function.py`'s separate stripper, reached here through this
    file's own, independent one).

    `spliced=True` is for text that already went through `splice()`: it drops
    the continuation branch so phase 2 is not applied a second time (a line
    comment ending in two backslashes + newline + a blank line ends at the
    blank line, as GCC reads it). The default stays for raw callers.
    """
    if not spliced:
        return _CODE_OR_COMMENT.sub(
            lambda m: m.group(0) if m.group(0)[0] in "\"'" else " ", text)
    # Already-spliced text: walk it with cdef's audited boundary finders, as
    # `cdef.mask()` does, rather than a second hand-written lexer. A regex
    # literal alternative runs an unterminated literal (`#define U "x` plus
    # two backslashes, in an `#if 0` block) on past the newline;
    # `literal_end` ends it there, as the compiler does. Literals are copied
    # VERBATIM (the patterns live in them).
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in ('"', "'"):
            end = literal_end(text, i, already_spliced=True)
            out.append(text[i:end])
            i = end
        elif c == "/" and text.startswith("/*", i):
            end = text.find("*/", i + 2)
            i = n if end < 0 else end + 2
            out.append(" ")
        elif c == "/" and text.startswith("//", i):
            i = line_comment_end(text, i, already_spliced=True)
            out.append(" ")
        else:
            out.append(c)
            i += 1
    return "".join(out)


# `.pattern = "A" "B", .callback = X` is legal C -- adjacent string literals
# concatenate -- so the string part is one-or-more literals, joined.
#
# The match is the WHOLE brace-enclosed entry, in exactly one shape:
#     { .pattern = "<literal(s)>", .callback = <bare identifier>
#       [, .tag = SCPI_TAG_X [| SCPI_TAG_Y ...]] [,] }
# The optional `.tag` is libscpi's third field, which the #1358 mid-stream gate
# uses; its grammar is _TAG_EXPR, shared with _TAG_AFTER so the two cannot
# disagree about what a tag is.
# Anything else in an entry -- a compound initializer (`A ? B : A`), a
# repeated designator (`.callback = A, .callback = B`, where C runs the LAST),
# or an extra field -- does not match, so registered_patterns' count guard
# exits loudly. A tolerant regex kept reading the FIRST token of such entries
# and approving a wiki row for a handler that never runs (#1196 audits r2 and
# r3, one per construct). Refusing every non-canonical shape closes the class
# instead of the next instance. Every live entry on main has this shape.
# #1401: SCPI_MAXP(n) is a .tag term too (the row's parameter maximum); it
# names no gate tag, so registered_stream_tags ignores it.
_TAG_EXPR = r"(?:(?:SCPI_TAG_[A-Z_]+|SCPI_MAXP\(\s*\d+\s*\))\s*\|?\s*)+"
_REGISTRATION = re.compile(
    r'\{\s*\.pattern\s*=\s*((?:"[^"]*"\s*)+),\s*'
    r'\.callback\s*=\s*([A-Za-z_]\w*)'
    r'(?:\s*,\s*\.tag\s*=\s*' + _TAG_EXPR + r')?\s*,?\s*\}')
_PATTERN_FIELD = re.compile(r"\.pattern\s*=")
# libscpi requires the command table to end with a {NULL, ...} sentinel. It is
# a real `.pattern =` field and deliberately not a command, so the parse guard
# below counts it as understood rather than as something it failed to read.
_NULL_SENTINEL = re.compile(r"\.pattern\s*=\s*NULL\b")
_NULL_ENTRY = re.compile(
    r"\{\s*\.pattern\s*=\s*NULL\s*,\s*\.callback\s*=\s*[A-Za-z_]\w*\s*,?\s*\}")
_TABLE_DECL = re.compile(
    r"scpi_command_t\s+scpi_commands\s*\[[^\]\n]*\]\s*=\s*\{")
_DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+([A-Za-z_]\w*)", re.M)
# `%:` is the digraph spelling of `#` (C99 6.4.6p3); at the start of a line
# it introduces a directive exactly as `#` does (#1196 r6).
_DIGRAPH_HASH = re.compile(r"^([ \t]*)%:", re.M)


def _directives_as_hash(src):
    """`src` with a line-leading `%:` digraph respelled `#`."""
    return _DIGRAPH_HASH.sub(r"\1#", src)


def _blank_literals(src):
    """`src` with the CONTENTS of string and char literals replaced by spaces.

    Length-preserving, so offsets found in the result index `src`. A literal
    ends at its closing quote or at a newline (an unterminated literal does
    not run on), as `cdef.literal_end` reads it. Used to locate the table
    declaration: one spelled inside a string is text, not a table (r6).
    """
    out = list(src)
    i, n = 0, len(src)
    while i < n:
        q = src[i]
        if q in "\"'":
            j = i + 1
            while j < n and src[j] not in (q, "\n"):
                if src[j] == "\\" and j + 1 < n and src[j + 1] != "\n":
                    out[j] = out[j + 1] = " "
                    j += 2
                    continue
                out[j] = " "
                j += 1
            i = j + 1
        else:
            i += 1
    return "".join(out)
_ONE_LITERAL = re.compile(r'"([^"]*)"')


def _joined(literal_group):
    """The C value of one or more adjacent string literals."""
    return "".join(_ONE_LITERAL.findall(literal_group))


def _spliced_and_live(scpi_c):
    """(spliced text, spliced text with comments stripped) for the table file."""
    if not os.path.exists(scpi_c):
        # A bare FileNotFoundError traceback in CI reads like the checker is
        # broken. It usually means the command table was moved or renamed,
        # which is a one-line fix once you know that is what happened.
        sys.exit(f"error: {scpi_c!r} not found. If the SCPI command table "
                 f"moved, pass --scpi <path> and update "
                 f".github/workflows/scpi-wiki-sync.yml.")
    with open(scpi_c, encoding="utf-8", errors="replace") as fh:
        raw = fh.read()
    # Phase 2 BEFORE comment recognition, as the compiler does (#1066): a
    # splice can CREATE a comment marker (`/` + backslash-newline + `/` is
    # `//`) or END a block comment early (`*` + backslash-newline + `/`),
    # shapes `_CODE_OR_COMMENT` cannot see on raw text. A `.pattern` entry
    # deleted that way used to stay in `live`.
    raw, _omap = splice(raw)
    live_src = strip_c_comments(raw, spliced=True)
    return raw, live_src


def registered_patterns(scpi_c):
    """(live, commented_out, live_list) for the .pattern strings in the table.

    `live` and `commented_out` are sets, as before. `live_list` is the RAW,
    non-deduplicated list of every live (non-commented) `.pattern` string, in
    table order, with repeats intact -- `live = set(live_list)` collapses two
    registrations sharing one pattern string into a single element, which is
    exactly the blind spot `duplicate_pattern_violations` exists to see
    through: S1/S2 (`style_violations`) only ever receive `live`, so they can
    never observe a duplicate that `live_list` still carries.

    Raises SystemExit if any `.pattern =` field fails to parse. That guard is
    the point: the failure mode of a regex-based extractor is not a wrong
    answer, it is a SILENTLY SMALLER `live` set -- and a command missing from
    `live` can never be reported as undocumented, so the gate would go green
    over exactly the drift it exists to catch. Better to fail loudly on a C
    construct this does not understand than to quietly stop checking it.
    """
    raw, live_src = _spliced_and_live(scpi_c)
    every = {_joined(g) for g, _ in _REGISTRATION.findall(raw)}
    live_list = [_joined(g) for g, _ in _REGISTRATION.findall(live_src)]
    live = set(live_list)

    declared = (len(_PATTERN_FIELD.findall(live_src))
                - len(_NULL_SENTINEL.findall(live_src)))
    parsed = len(live_list)
    if declared != parsed:
        sys.exit(f"error: {scpi_c!r} has {declared} live '.pattern =' command "
                 f"fields but only {parsed} parsed as registrations. An entry "
                 f"uses a form this checker does not understand, and would be "
                 f"silently omitted from the check -- so a command missing "
                 f"from the wiki could never be reported. Extend "
                 f"_REGISTRATION in tools/lint/scpi_wiki_sync.py.")
    _require_canonical_table(scpi_c, live_src)
    return live, every - live, live_list


def _require_canonical_table(scpi_c, live_src):
    """Exit unless the table holds ONLY canonical entries, and no macro
    renames a registered callback (#1196 audits r2-r4).

    The callback check is only as good as the claim "the identifier written
    in the entry is the function that runs". Each audit round found one more
    C construct that breaks that claim while the per-entry regex still
    matched: a compound initializer, a repeated designator, an array
    designator OUTSIDE the entry braces (`[0].callback = B`, later
    initializers win), and a `#define` aliasing the name. Point fixes cannot
    end that list, so this states the grammar instead and refuses everything
    outside it:
      1. after removing every canonical entry and the NULL sentinel, the
         table body may contain only commas and whitespace;
      2. no `#define` anywhere in the source tree (every `.c`/`.h` under the
         nearest ancestor holding `.git`, plus every file of any suffix those
         reach by a quoted `#include`, #1316) may name a registered callback.
    An `#include` INSIDE the table braces is refused outright (r5): the
    included text is initializer syntax this check never reads.
    Both hold on main today, so neither refuses anything real.

    THREAT MODEL. This is a DRIFT check: it catches a wiki row that names a
    callback the table does not register, when both were edited honestly.
    It is not a C preprocessor, and source written to defeat it can. The
    constructs it does model (splices, comments, the `%:` digraph, `#include`
    inside the table, a callback renamed by `#define` anywhere in .c/.h or
    in any file those quote-include, a second live table declaration) are
    refused. ACCEPTED RESIDUALS, each needing deliberately crafted source: a
    `#define` alias in a file reached only by an angle-bracket include, or
    only through an -I path outside the tree; macros supplied with -D on the
    compiler command line; trigraphs (off in gnu99, which XC32 uses).
    """
    # Preprocessor lines are blanked first: they are not initializer syntax,
    # an unterminated literal in an `#if 0` line must not swallow the table's
    # closing brace (#1066's fixtures), and a `#define` that renames a
    # callback is caught by rule 2 below. An `#include` becomes a bare token
    # instead, so one inside the table is residue and is refused.
    live_src = _directives_as_hash(live_src)
    live_src = re.sub(r"^[ \t]*#[ \t]*include\b[^\n]*", " __INCLUDE_IN_TABLE__ ",
                      live_src, flags=re.M)
    live_src = re.sub(r"^[ \t]*#[^\n]*", "", live_src, flags=re.M)
    decls = list(_TABLE_DECL.finditer(_blank_literals(live_src)))
    if len(decls) > 1:
        sys.exit(f"error: {scpi_c!r} has {len(decls)} live "
                 f"'scpi_command_t scpi_commands[] = {{' declarations outside "
                 f"string literals (one may be in an '#if 0' block); cannot "
                 f"tell which is the compiled table.")
    m = decls[0] if decls else None
    if not m:
        sys.exit(f"error: cannot locate 'scpi_command_t scpi_commands[] = {{' "
                 f"in {scpi_c!r}, so the table's contents cannot be checked "
                 f"for constructs this checker does not understand.")
    i, depth, in_str = m.end(), 1, False
    while depth and i < len(live_src):
        c = live_src[i]
        if in_str:
            if c == "\\":
                i += 1
            elif c in ('"', "\n"):      # a literal also ends at its newline
                in_str = False
        elif c == '"':
            in_str = True
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        i += 1
    if depth:
        sys.exit(f"error: the command table in {scpi_c!r} has no closing brace.")
    body = live_src[m.end():i - 1]
    residue = re.sub(r"[\s,]", "",
                     _NULL_ENTRY.sub("", _REGISTRATION.sub("", body)))
    if residue:
        sys.exit(f"error: the command table in {scpi_c!r} contains something "
                 f"other than canonical '{{ .pattern = \"...\", .callback = "
                 f"NAME [, .tag = SCPI_TAG_X] }}' entries (starting {residue[:60]!r}). A designator, "
                 f"directive or expression outside an entry can change which "
                 f"callback runs, so the callback check would be validating the "
                 f"wrong name. Write the entry canonically, or extend "
                 f"_require_canonical_table in tools/lint/scpi_wiki_sync.py.")
    callbacks = {cb for _g, cb in _REGISTRATION.findall(live_src)}
    if not callbacks:
        return
    # Cheap pre-filter on SPLICED raw text (a backslash-newline cannot hide a
    # name from it): only a file that mentions a callback name at all can
    # define one, so only those pay for comment stripping. Without it the
    # scan stripped all of wolfSSL on every run.
    named = re.compile(r"\b(?:%s)\b" % "|".join(
        re.escape(c) for c in sorted(callbacks)))
    for path, text in _scanned_sources(scpi_c):
        if "define" not in text or not named.search(text):
            continue
        # Comments are stripped BEFORE the digraph is respelled: a directive
        # may follow a comment on its line (`/* c */ %:define`), r7.
        src = _directives_as_hash(strip_c_comments(text, spliced=True))
        aliased = sorted(set(_DEFINE.findall(src)) & callbacks)
        if aliased:
            sys.exit(f"error: {path!r} #defines registered callback name(s) "
                     f"{aliased}. The wiki's Firmware Callback column cannot be "
                     f"checked against a macro, because the function that runs "
                     f"is whatever it expands to.")


_QUOTED_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"\n]+)"', re.M)
# A line holding both `include` and a block-comment marker: the only lines
# where a comment can sit inside or before a directive and hide its operand
# from _QUOTED_INCLUDE on the raw text (#1316 r1).
_INCLUDE_NEAR_COMMENT = re.compile(
    r"^[^\n]*(?:/\*|\*/)[^\n]*include|^[^\n]*include[^\n]*(?:/\*|\*/)", re.M)


def _source_tree_files(scpi_c):
    """Every file, any suffix, under the source tree that holds the table.

    The tree is the nearest ancestor holding `.git` (a dir, or a worktree's
    file); with none, the table's own directory. `.git` and every
    `build`/`dist` directory are pruned. `_scanned_sources` decides which of
    these the alias scan reads.
    """
    here = os.path.dirname(os.path.abspath(scpi_c))
    root, d = here, here
    while True:
        if os.path.exists(os.path.join(d, ".git")):
            root = d
            break
        parent = os.path.dirname(d)
        if parent == d:
            break
        d = parent
    files = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(n for n in dirnames
                             if n not in (".git", "build", "dist"))
        files.extend(os.path.join(dirpath, f) for f in sorted(filenames))
    return files


def _resolve_quoted_include(name, files):
    """The in-tree files a quoted `#include "name"` may mean.

    Every file in `files` (the pruned tree) whose path ENDS with the
    include's path, after any leading `..` steps. The compiler searches the
    includer's own directory and then the project's -I paths, which this
    checker does not know; the file it picks always ends with that path, so
    it is always in this set. The match ignores case, because XC32 builds on
    Windows, where `"Aliases.INC"` opens `aliases.inc`. Taking more than the
    compiler would can only add files to the alias scan; it never hides one.
    """
    parts = [p for p in name.replace("\\", "/").split("/") if p not in ("", ".")]
    while ".." in parts:
        parts = parts[parts.index("..") + 1:]
    if not parts:
        return []
    tail = (os.sep + os.path.join(*parts)).lower()
    return [f for f in files if f.lower().endswith(tail)]


def _scanned_sources(scpi_c):
    """Yield (path, spliced text) for every file the alias scan reads.

    That is every .c/.h under the source tree (`_source_tree_files`), then every
    file reached from those by a quoted `#include` that resolves inside the
    tree, whatever its suffix, transitively (#1316): `#include "aliases.inc"`
    can rename a callback exactly as a header can. Refusing non-.h includes
    instead is not an option, because wolfSSL legitimately includes `.i`
    files and another `.c`.

    Each file is read and spliced ONCE, here (Phase 2 via the shared
    splice(); a second pass would join a line onto a `//` comment the
    compiler leaves it out of, r6). Includes are found on that spliced text
    with the `%:` digraph respelled, both as written and with comments
    replaced by the space the compiler sees, so `#include /* c */ "x.inc"`
    and `/* c */ #include "x.inc"` are followed (r1); the comment-stripped
    pass runs only on files with a line holding `include` and a block-comment
    marker, the only place a comment can hide an operand. An include inside
    a comment or `#if 0` is followed too: an extra file can only add to the
    scan. `.c`/`.h` are matched ignoring case, as Windows does (r1): every
    in-tree one is scanned anyway, so only other targets are resolved. An
    include that resolves only outside the tree, or through angle brackets,
    is out of scope.
    """
    files = _source_tree_files(scpi_c)
    queue = [f for f in files if f.lower().endswith((".c", ".h"))]
    seen = set(queue)
    i = 0
    while i < len(queue):
        path = queue[i]
        i += 1
        with open(path, encoding="utf-8", errors="replace") as fh:
            text = splice(fh.read())[0]
        yield path, text
        if "include" not in text:
            continue
        names = set(_QUOTED_INCLUDE.findall(_directives_as_hash(text)))
        if _INCLUDE_NEAR_COMMENT.search(text):
            names.update(_QUOTED_INCLUDE.findall(_directives_as_hash(
                strip_c_comments(text, spliced=True))))
        for name in sorted(names):
            if name.lower().endswith((".c", ".h")):
                continue
            for target in _resolve_quoted_include(name, files):
                if target not in seen:
                    seen.add(target)
                    queue.append(target)


def clean_callback_cell(cell):
    """The callback identifier in a wiki Firmware Callback cell.

    NOT clean_cell: that one is for COMMAND cells and cuts at the first
    backslash (an escaped argument), so a Markdown-escaped `SCPI\\_Real\\_Bogus`
    read as `SCPI` and `SCPI\\_Real`-style cells were truncated (#1196 r4).
    Here code/emphasis marks are dropped, `\\_` is unescaped, and the leading
    identifier is taken, so trailing prose ("SCPI_X (see note)") is ignored.
    """
    s = cell.replace("`", "").replace("\\_", "_").replace("*", "").strip()
    # `_x_` / `__x__` is Markdown emphasis around the name, not part of it.
    em = re.fullmatch(r"(_{1,2})([A-Za-z]\w*?)\1", s)
    if em:
        s = em.group(2)
    m = re.match(r"[A-Za-z_]\w*", s)
    return m.group(0) if m else s


def _short_form(node):
    """The node truncated at its first lowercase letter -- libscpi's short form."""
    for i, c in enumerate(node):
        if c.islower():
            return node[:i]
    return node


def style_violations(live):
    """(short_violations, ambiguous_pairs) -- the #907 house-style gate.

    short_violations: sorted [(pattern, node)] where `node`'s short form is
    under 2 characters -- 0 (the node starts lowercase, e.g. the pre-#907
    `chanCALM`: an empty short form does NOT mean only the full spelling is
    ever legal -- `matchPattern`'s short arm ALSO matches the EMPTY string
    (`compareStr`, utils.c:347, compares equal lengths, and 0 == 0), so the
    DEGENERATE header `CONF:ADC:` -- a trailing colon with nothing after it
    -- used to dispatch here silently) or 1 (typeable but identifies
    nothing, and see below -- on this table it already collides). An empty
    node (an `A::B` typo) is reported with node='' rather than crashing.

    ambiguous_pairs: sorted [((pattern, pattern, ...), [spelling, ...])] --
    every set of >=2 registered patterns that accept at least one identical
    spelling, with every such shared spelling listed. A pattern's accepted
    spellings are the cartesian product, across its `:`-separated nodes, of
    {node.upper(), short_form(node).upper() if non-empty}, `?` kept
    significant, matching `compareStr`'s case-insensitive, equal-length
    comparison (libscpi/src/utils.c:347). Two patterns sharing a spelling is
    a SILENT collision: `findCommandHeader` (libscpi/src/parser.c:177)
    returns the FIRST match in table order, so every pattern but the winner
    is simply unreachable by that spelling -- no -113, no error, just the
    wrong command running. S2 models a node's spellings as its full form
    plus its short form when that is non-empty. A lowercase-start node's
    EMPTY short arm is deliberately NOT modelled as a spelling, although it
    DOES match the degenerate empty node (see short_violations above):
    S1 already rejects every such pattern, so S2 would only repeat that
    report. An empty node (an `A::B` typo) has no spelling at all, so
    its whole pattern is skipped for S2.

    Deliberately NOT checked: an upper bound on short-form length. See the
    module docstring's HOUSE STYLE section.
    """
    short_violations = []
    spelling_owners = {}  # spelling -> set of patterns claiming it
    for pat in sorted(live):
        base = pat.rstrip("?")
        is_query = pat.endswith("?")
        node_forms = []
        unmatchable = False
        for node in base.split(":"):
            if not node:
                short_violations.append((pat, node))
                unmatchable = True
                continue
            sf = _short_form(node)
            if len(sf) < 2:
                short_violations.append((pat, node))
            forms = {node.upper()}
            if sf:
                forms.add(sf.upper())
            node_forms.append(sorted(forms))
        if unmatchable:
            continue
        for combo in itertools.product(*node_forms):
            spelling = ":".join(combo) + ("?" if is_query else "")
            spelling_owners.setdefault(spelling, set()).add(pat)

    by_pair = {}
    for spelling, owners in spelling_owners.items():
        if len(owners) > 1:
            by_pair.setdefault(tuple(sorted(owners)), set()).add(spelling)
    ambiguous = sorted((pair, sorted(spellings))
                        for pair, spellings in by_pair.items())
    return sorted(set(short_violations)), ambiguous


def apply_style_allowlist(short_violations, ambiguous, allowlist):
    """Drop entries fully explained by `allowlist` (see STYLE_ALLOWLIST).

    A short_violations entry is dropped when its OWN pattern is allowlisted.
    An ambiguous_pairs entry is dropped only when EVERY pattern in the
    colliding set is allowlisted -- a collision between one allowlisted
    legacy alias and one ordinary command would still be a live, unexplained
    defect and must not be silenced by the alias's presence alone.
    """
    kept_short = [(p, n) for p, n in short_violations if p not in allowlist]
    kept_ambig = [(pair, spellings) for pair, spellings in ambiguous
                  if not all(p in allowlist for p in pair)]
    return kept_short, kept_ambig


def duplicate_pattern_violations(live_list):
    """Sorted list of `.pattern` strings registered more than once (S3).

    Takes the RAW, non-deduplicated registration list (`registered_patterns`'s
    `live_list`) rather than the `live` set S1/S2 use -- `live = set(live_list)`
    is exactly where a duplicate disappears, so a checker fed `live` can never
    see one no matter how it compares spellings.

    Deliberately no allowlist and no callback comparison. Two registrations
    sharing one exact pattern string are indistinguishable to `matchPattern`
    regardless of what their callbacks do: `findCommandHeader`
    (libscpi/src/parser.c:177) returns on the FIRST table match, so every
    later row with the identical string is silently unreachable, full stop --
    there is no "acceptable" duplicate to allowlist, unlike S1/S2 where a
    pre-existing alias can be a known, named, deliberate exception.
    """
    counts = {}
    for pat in live_list:
        counts[pat] = counts.get(pat, 0) + 1
    return sorted(pat for pat, n in counts.items() if n > 1)


# A node in the checker's modelled domain is one or more letters/digits --
# nothing else. '#' and '[...]' are never legal here; '?' and '*' are valid
# ONLY at the whole-pattern boundary (trailing / leading respectively) and
# are stripped from the pattern before nodes are checked against this.
_DOMAIN_NODE = re.compile(r'^[A-Za-z0-9]+$')


def domain_violations(live):
    """Sorted [(pattern, construct)] for live patterns using SCPI syntax
    S1/S2/S3 above do not model -- see the module docstring's DOMAIN GUARD
    section for the full rationale.

    S1/S2/S3 (`style_violations`, `duplicate_pattern_violations`) split a
    pattern on ':' and treat every other character as an ordinary letter.
    libscpi's own parser does not: `matchPattern` (utils.c:478) strips a
    trailing '#' repeat-count suffix and accepts the spelling without it too,
    and `matchCommand` expands a '[...]' optional node into multiple
    accepted spellings. Neither is a character the tokenizer above
    understands, so a live pattern using either could collide with another
    registration at the parser while every check above reports clean.

    Rather than extend the tokenizer to model '#'/'[...]' (combinatorial for
    '[...]', a second matcher for '#'), this refuses any pattern outside the
    domain the existing checks actually reason about: letters and digits,
    ':' node separators, a trailing '?' (and ONLY trailing), a leading '*'
    (and ONLY leading, restricted to the IEEE common commands on the real
    table). The leading '*' and trailing '?' are stripped from the pattern
    before the remaining nodes are checked against `_DOMAIN_NODE`, so a '*'
    or '?' anywhere else in the pattern also fails here (caught by the node
    scan below, since neither survives inside a node once the boundary
    characters are gone).

    No allowlist, matching S3's own reasoning: there is no acceptable
    instance of a construct this checker cannot parse -- the fix for a real
    '#' or '[...]' pattern is to extend the checker, not to except it.
    """
    violations = []
    for pat in sorted(live):
        core = pat[1:] if pat.startswith("*") else pat
        core = core[:-1] if core.endswith("?") else core
        construct = None
        if "#" in core:
            construct = "'#' repeat-count suffix (matchPattern strips it " \
                        "and also accepts the spelling without it)"
        elif "[" in core or "]" in core:
            construct = "'[...]' optional node (matchCommand expands it " \
                        "into multiple accepted spellings)"
        else:
            for node in core.split(":"):
                if _DOMAIN_NODE.match(node):
                    continue
                if "?" in node:
                    construct = "'?' outside the final position"
                elif "*" in node:
                    construct = "'*' outside the first position"
                else:
                    construct = f"non-alphanumeric node {node!r}"
                break
        if construct:
            violations.append((pat, construct))
    return violations


def is_form_of(written, pattern):
    """True if `written` is a way libscpi would actually accept `pattern`.

    libscpi accepts exactly TWO spellings of each node and no others
    (`matchPattern`, libraries/scpi/libscpi/src/utils.c:478):

        compareStr(full node)            || compareStr(node truncated at the
                                            first lowercase letter)

    and `compareStr` (utils.c:347) requires the lengths to be EQUAL. So for
    `CONFigure` only `CONFigure` and `CONF` are legal -- `CONFig` is not, and
    the device answers -113 for it.

    This is stricter than CLAUDE.md's prose rule ("must contain all letters
    that are in CAPS"), which an earlier version of this function implemented
    as "any prefix keeping the capitals". That accepted `CONFig:ADC:OBDiag`,
    so a wiki row spelled that way vouched for a command the firmware would
    reject -- a false pass in both directions at once. The shipped matcher, not
    the prose, is the authority here, because the whole question this tool asks
    is what the device does.

    The trailing '?' must match exactly: query and setter are registered
    separately with distinct callbacks, and this codebase contains a split
    pair (`SYSTem:COMMunicate:LAN:DNS1` is registered, `...:DNS1?` is not).
    """
    if written.endswith("?") != pattern.endswith("?"):
        return False
    w_nodes = written.rstrip("?").split(":")
    p_nodes = pattern.rstrip("?").split(":")
    if len(w_nodes) != len(p_nodes):
        return False
    for w, n in zip(w_nodes, p_nodes):
        if w.upper() != n.upper() and w.upper() != _short_form(n).upper():
            return False
    return True


def clean_cell(cell):
    """The bare command in a table's first cell.

    Rows are not uniform: some carry the argument in the command cell
    (`SYSTem:MEMory:SD:BUFfer \\<bytes\\>`), some wrap it in backticks, and one
    slipped a `<br>` in. Taking the cell verbatim reported those commands as
    BOTH undocumented and ghosts -- the same row failing in both directions,
    which is the signature of a parsing bug rather than real drift.
    """
    cell = cell.replace("`", "").replace("<br>", " ").strip()
    cell = re.split(r"[\s\\<(]", cell, 1)[0]      # drop a trailing argument
    return cell.strip().rstrip(",")


def _lower(values):
    return {v.lower() for v in values}


def split_row(line):
    """Cells of a markdown table row, splitting on UNESCAPED pipes only.

    The wiki writes `SYSTem:STReam:BENCHmark \\<0\\|1\\|2\\>` in a first cell.
    Splitting on every '|' truncated that command to `SYSTem:STReam:BENCHmark
    \\<0\\` and reported it as a ghost.
    """
    parts = re.split(r"(?<!\\)\|", line.strip().strip("|"))
    return [c.strip() for c in parts]


def wiki_rows(wiki_dir):
    """[(command, whole row)] -- see _iter_command_rows."""
    return [(cmd, row) for cmd, row, _hdr in _iter_command_rows(wiki_dir)]


CALLBACK_COLUMNS = ("firmware callback", "callback")  # three wiki tables say plain "Callback"


def wiki_callbacks(wiki_dir):
    """[(command, callback cell)] for rows of tables with a Firmware Callback column.

    The cell is `clean_cell`-normalised ('' when empty). Tables without that
    column (the SPIBus diagnostics table has three) yield nothing: the check
    is about a column that exists, not about inventing one.
    """
    out = []
    for cmd, row, hdr in _iter_command_rows(wiki_dir):
        name = next((c for c in CALLBACK_COLUMNS if c in hdr), None)
        if name is None:
            continue
        cells = split_row(row)
        idx = hdr.index(name)
        cell = cells[idx] if idx < len(cells) else ""
        out.append((cmd, clean_callback_cell(cell)))
    return out


def registered_callbacks(scpi_c):
    """[(pattern, callback)] for every LIVE registration, in table order (#1196)."""
    _raw, live_src = _spliced_and_live(scpi_c)
    return [(_joined(g), cb) for g, cb in _REGISTRATION.findall(live_src)]


def callback_violations(callbacks, wiki_cbs):
    """Wiki rows whose Firmware Callback cell is not the callback that runs.

    `callbacks` is registered_callbacks(), in TABLE ORDER; `wiki_cbs` is
    wiki_callbacks(). The expected callback is the FIRST registration whose
    pattern accepts the wiki spelling (`is_form_of`), because that is the only
    one libscpi dispatches to: `findCommandHeader` (libscpi parser.c) returns
    on the first `matchCommand` hit. Accepting ANY matching registration would
    pass `SYST:S | SCPI_StopStreaming`, a spelling that reaches
    SCPI_StartStreaming (#1035). Returns sorted (wiki command, wiki cell,
    (expected callback,)) for each mismatch, including an EMPTY cell, since a
    row that is supposed to carry a handler name and does not is the same
    unenforced promise. Rows naming no live pattern are the ghost check's
    business, not this one's.
    """
    bad = set()
    for cmd, cell in wiki_cbs:
        first = next((cb for pat, cb in callbacks if is_form_of(cmd, pat)), None)
        if first is not None and cell != first:
            bad.add((cmd, cell, (first,)))
    return sorted(bad)


def _iter_command_rows(wiki_dir):
    """Yield (command, whole row, header cells) for the rows of the COMMAND tables.

    Rows are taken from tables whose header's first column is "SCPI Command",
    rather than by pattern-matching the first cell. The first version used a
    regex requiring at least one ':', which silently ignored every IEEE common
    command (`*IDN?`, `*CLS`, `*RST`) and single-node commands like `help` --
    so a stale or invented row in those families could never be reported.
    Loosening the regex instead would have been worse: `| Probe | Stage |` and
    the various field-reference tables would start yielding "commands" like
    `Probe` and `Bit`.

    Keying on the header is exact. Every command table in the wiki uses it.
    """
    files = sorted(glob.glob(os.path.join(wiki_dir, "*.md")))
    if not files:
        sys.exit(f"error: no .md files under {wiki_dir!r} -- is the wiki cloned?")
    for path in files:
        with open(path, encoding="utf-8", errors="replace") as fh:
            body = fh.read()

        in_command_table = False
        header = []
        for line in body.split("\n"):
            if not line.lstrip().startswith("|"):
                in_command_table = False          # any non-row ends the table
                continue
            cells = split_row(line)
            if not cells:
                continue
            first = cells[0]
            if first.lower() in ("scpi command", "command"):  # header: rows below are commands
                in_command_table = True
                # Markdown emphasis/code marks are not part of a column name:
                # `**Firmware Callback**` must still select the column, or the
                # callback check silently skips the whole table (#1196 r3).
                header = [re.sub(r"[*_`]", "", c).strip().lower() for c in cells]
                continue
            # Cells of NON-command tables are not consulted at all (#807). They
            # used to be, as a weaker kind of mention, because the legacy-alias
            # table names its commands in the SECOND column and four shipped
            # aliases would otherwise read as undocumented. But an audit
            # mutation-proved that any coincidental cell anywhere in the wiki
            # could then vouch for a command whose real row had been deleted --
            # green, red, green, with the unrelated cell carrying the verdict.
            # Those four are explicit allowlist entries now, which is strictly
            # tighter and says out loud what the fallback only implied.
            if not in_command_table:
                continue
            if set(first) <= set("-: "):          # the |---|---| separator
                continue
            first = clean_cell(first)
            if first:
                yield first, line, header


# #1353: the commands the mid-stream gate lets through are documented in ONE
# wiki table whose header's first cell is this text, second cell the tag:
#   | Allowed while streaming | Tag | Notes |
#   | SYSTem:STReam:STOP      | STREAM_OK | ... |
# One table rather than a column on all ~30 command tables: a client asking
# "what may I send during a stream?" reads one list, and the comparison below
# is exact in both directions either way. Its header is not "SCPI Command", so
# wiki_rows() does not read it and it cannot vouch for a command's own row.
STREAM_TABLE_HEADER = "allowed while streaming"
STREAM_TAGS = ("STREAM_OK", "SESSION")
_TAG_AFTER = re.compile(r"\s*,\s*\.tag\s*=\s*(" + _TAG_EXPR + r")")


def registered_stream_tags(scpi_c):
    """{pattern: tag} for every live row carrying a .tag, tag without the
    SCPI_TAG_ prefix. A row with more than one tag maps to "+"-joined names,
    which matches no wiki tag and so is reported rather than guessed."""
    with open(scpi_c, encoding="utf-8", errors="replace") as fh:
        raw = fh.read()
    raw, _omap = splice(raw)
    live_src = strip_c_comments(raw, spliced=True)
    out = {}
    for m in _REGISTRATION.finditer(live_src):
        # m.end() is past the closing brace; the tag follows the callback.
        t = _TAG_AFTER.match(live_src, m.end(2))
        if t is None:
            continue
        names = sorted(n[len("SCPI_TAG_"):]
                       for n in re.findall(r"SCPI_TAG_[A-Z_]+", t.group(1)))
        if not names:
            continue        # a .tag carrying only SCPI_MAXP (#1401)
        out[_joined(m.group(1))] = "+".join(names)
    return out


def wiki_stream_rows(wiki_dir):
    """[(command, tag, line)] from every "Allowed while streaming" table."""
    rows = []
    for path in sorted(glob.glob(os.path.join(wiki_dir, "*.md"))):
        with open(path, encoding="utf-8", errors="replace") as fh:
            body = fh.read()
        inside = False
        for line in body.split("\n"):
            if not line.lstrip().startswith("|"):
                inside = False
                continue
            cells = split_row(line)
            if cells and cells[0].lower() == STREAM_TABLE_HEADER:
                inside = True
                continue
            if not inside or not cells or set(cells[0]) <= set("-: "):
                continue
            cmd = clean_cell(cells[0])
            tag = (cells[1].replace("`", "").strip().upper()
                   if len(cells) > 1 else "")
            if cmd:
                rows.append((cmd, tag, line))
    return rows


def stream_table_drift(tags, wiki_rows_):
    """(missing, wrong_tag, ghosts) between the table's tags and the wiki.

    missing   -- tagged in firmware, no wiki row names it;
    wrong_tag -- (pattern, firmware tag, wiki tag) where they disagree;
    ghosts    -- wiki rows naming no tagged pattern (a command the gate
                 REFUSES mid-stream, documented as allowed)."""
    missing, wrong = [], []
    for pat in sorted(tags):
        hits = [(c, t) for c, t, _ in wiki_rows_ if is_form_of(c, pat)]
        if not hits:
            missing.append(pat)
        else:
            for _c, t in hits:
                if t != tags[pat]:
                    wrong.append((pat, tags[pat], t))
    ghosts = sorted({c for c, _t, _l in wiki_rows_
                     if not any(is_form_of(c, p) for p in tags)})
    return missing, wrong, ghosts


def _self_test_stream_table():
    """The #1353 table comparison, both directions, on synthetic inputs."""
    import tempfile
    cases = failures = 0
    tbl = ("{\n"
           '    {.pattern = "SYSTem:STReam:STOP", .callback = Stop, '
           ".tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(0),},\n"
           '    {.pattern = "SYSTem:STReam:START", .callback = Start, '
           ".tag = SCPI_TAG_SESSION,},\n"
           '    /* {.pattern = "SYSTem:DEAD?", .callback = D, '
           ".tag = SCPI_TAG_STREAM_OK,}, */\n"
           # #1401: a .tag carrying only SCPI_MAXP names no gate tag, so
           # REboot stays untagged (the ghost case below depends on it).
           '    {.pattern = "SYSTem:REboot", .callback = Reboot, '
           ".tag = SCPI_MAXP(0),},\n"
           "    {.pattern = NULL, .callback = NULL,},\n}\n")
    good_wiki = ("| Allowed while streaming | Tag | Notes |\n"
                 "|---|---|---|\n"
                 "| `SYST:STR:STOP` | `STREAM_OK` | stop |\n"
                 "| SYSTem:STReam:START | SESSION | restart |\n")
    def run(wiki):
        with tempfile.TemporaryDirectory() as td:
            sc = os.path.join(td, "t.c")
            with open(sc, "w") as fh:
                fh.write(tbl)
            os.mkdir(os.path.join(td, "w"))
            with open(os.path.join(td, "w", "p.md"), "w") as fh:
                fh.write(wiki)
            return stream_table_drift(registered_stream_tags(sc),
                                      wiki_stream_rows(os.path.join(td, "w")))
    for why, wiki, want in (
            ("agreeing table (short form accepted, comment ignored)",
             good_wiki, ([], [], [])),
            ("a tagged command with no row is missing",
             good_wiki.replace("| SYSTem:STReam:START | SESSION | restart |\n",
                               ""), (["SYSTem:STReam:START"], [], [])),
            ("a wrong tag is reported",
             good_wiki.replace("| SESSION |", "| STREAM_OK |"),
             ([], [("SYSTem:STReam:START", "SESSION", "STREAM_OK")], [])),
            ("a refused command documented as allowed is a ghost",
             good_wiki + "| SYSTem:REboot | STREAM_OK | no |\n",
             ([], [], ["SYSTem:REboot"])),
            ("no table at all: every tagged command is missing",
             "| SCPI Command | Description |\n|---|---|\n",
             (["SYSTem:STReam:START", "SYSTem:STReam:STOP"], [], []))):
        cases += 1
        got = run(wiki)
        if got != want:
            failures += 1
            print(f"  FAIL stream table: {why}: got {got!r} want {want!r}")
    return cases, failures


# #1196 part 2: the ARGUMENTS. Every row declares the most parameters its
# callback can read, SCPI_MAXP(n), and scpi_param_bound.py pins that n to the
# code. So a new optional argument raises n, and a wiki row that does not show
# it is found here instead of passing. The table does not NAME its parameters,
# so the check counts the arguments of each written-out use.
#
# It counts only a PLAIN use: one command and simple arguments, and nothing
# else on the line. It does not look for a command inside free text: every form
# a partial SCPI grammar did not know was a way to pass wrongly (two audit
# rounds, nine findings). So anything else FAILS in the Example column, and
# counts for nothing in the other cells, where it can only lead to a failure.
_MAXP = re.compile(r"SCPI_MAXP\(\s*(\d+)\s*\)")
PLACEHOLDER_CALLBACK = "SCPI_NotImplemented"  # answers an error, reads nothing
# Each argument form is a subset of one token in libscpi's lexer.c, except the
# wiki's own <placeholder>. Not plain, on purpose: block data, expressions,
# units, a space inside a number or before a comma (`1 ,2` is refused with
# -151), 0x48 (refused with -101; #H48 is right).
_PLAIN_ARGUMENT = (
    r"""(?:"(?:[ !#-~]|"")*"|'(?:[ -&(-~]|'')*'"""
    r"|<[^<>,]+>"
    r"|#[Hh][0-9A-Fa-f]+|#[Qq][0-7]+|#[Bb][01]+"
    r"|[-+]?(?:[0-9]+\.?[0-9]*|\.[0-9]+)(?:[Ee][-+]?[0-9]+)?"
    r"|[A-Za-z][A-Za-z0-9_]*)")
# A root colon is allowed, but not before a common command: `:*ESE 1` is -101.
_PLAIN_USE = re.compile(
    r"((?:\*|:?)[A-Za-z][A-Za-z0-9_]*(?::[A-Za-z][A-Za-z0-9_]*)*\??)"
    r"(?: +(" + _PLAIN_ARGUMENT + r"(?:, *" + _PLAIN_ARGUMENT + r")*))? *")
NO_EXAMPLE = ("", "-")


def registered_maxima(scpi_c):
    """[(pattern, callback, maximum or None)] for every LIVE row, in order."""
    _raw, live_src = _spliced_and_live(scpi_c)
    out = []
    for m in _REGISTRATION.finditer(live_src):
        tag = _TAG_AFTER.match(live_src, m.end(2))
        n = _MAXP.search(tag.group(1)) if tag else None
        out.append((_joined(m.group(1)), m.group(2),
                    int(n.group(1)) if n else None))
    return out


def plain_use(text):
    """(header, number of arguments) if `text` is one plain use, else None."""
    m = _PLAIN_USE.fullmatch(text)
    if not m:
        return None
    return (m.group(1).lstrip(":"),
            len(re.findall(_PLAIN_ARGUMENT, m.group(2) or "")))


# As Markdown pairs them: a run of backticks closes at the next run of the
# same length. An escaped backtick, or a run that never closes, opens nothing.
_CODE_SPAN = re.compile(r"\\[\\`]|(`+)(?!`)(.+?)(?<!`)\1(?!`)|`+")
_ESCAPE = re.compile(r"\\([!-/:-@\[-`{-~])|(&#?\w+;)")
_LINE_BREAK = re.compile(r"<br\s*/?>", re.I)
# HTML the command tables use. Any other tag outside a code span is most likely
# a <placeholder> that lacks its backslashes, and the page does not show it.
_SHOWN_TAGS = {"br", "ul", "li"}


def _spans(cell):
    """[(is code, raw text)] of a cell, in order. The table itself turns
    `\\|` into `|`, before anything else reads the cell."""
    out, pos, cell = [], 0, cell.replace("\\|", "|")
    for m in _CODE_SPAN.finditer(cell):
        if not m.group(1):
            continue
        out += [(False, cell[pos:m.start()]), (True, m.group(2))]
        pos = m.end()
    return out + [(False, cell[pos:])]


def _hidden_tags(cell):
    """The tags in a cell that Markdown drops, with what is in them."""
    text = "\0".join(raw for code, raw in _spans(cell) if not code)
    tags = re.findall(r"<[A-Za-z/!?][^<>]*>?", _ESCAPE.sub("\0", text))
    return [t for t in tags
            if re.match(r"</?([\w-]*)", t).group(1).lower() not in _SHOWN_TAGS]


def as_shown(cell):
    """[(is code, text)] of a cell as the page shows it: escapes and entities
    are undone outside `code spans` only, where <br> becomes a newline. Inside
    one, everything is literal."""
    def text(part):
        part = _LINE_BREAK.sub("\n", part)
        return _ESCAPE.sub(lambda m: m.group(1) or html.unescape(m.group(2)),
                           part)
    return [(code, raw if code else text(raw))
            for code, raw in _spans(cell)]


def example_lines(cell):
    """The lines of an Example cell; none if it says there is no example."""
    shown = "".join(part for _code, part in as_shown(cell))
    return [ln.strip(" ") for ln in shown.split("\n")
            if ln.strip(" ") not in NO_EXAMPLE]


def text_uses(cell, whole=False):
    """[(header, arguments)] for each `code span` that is a plain use once its
    [optional] brackets are dropped. Other spans count for nothing. `whole`
    reads the cell as one use: a command cell may be `CMD <bytes>`."""
    parts = as_shown(cell)
    spans = ([re.sub(r" *\n *", " ", "".join(p for _code, p in parts))]
             if whole else [p for code, p in parts if code])
    uses = (plain_use(re.sub(r"[\[\]]", "", s).strip(" ")) for s in spans)
    return [u for u in uses if u]


def unseen_text(wiki_dir):
    """[where and what] for wiki text that readers cannot see but this file
    would read: an HTML comment; in a command row, a cell beyond the last
    column (an unescaped `|` is the usual cause) or a tag such as <name>."""
    out = []
    for path in sorted(glob.glob(os.path.join(wiki_dir, "*.md"))):
        with open(path, encoding="utf-8", errors="replace") as fh:
            out += [f"{os.path.basename(path)}:{no}: an HTML comment (<!--)"
                    for no, line in enumerate(fh, 1) if "<!--" in line]
    for cmd, row, hdr in _iter_command_rows(wiki_dir):
        cells = split_row(row)
        if len(cells) > len(hdr):
            out.append(f"{cmd}: {len(cells)} cells in a table of {len(hdr)} "
                       f"columns (write | inside a cell as \\|)")
        out += [f"{cmd}: {tag} is read as HTML (write \\<name\\>, or put it "
                f"in `backticks`)" for c in cells for tag in _hidden_tags(c)]
    return out


def load_argument_waivers(path):
    """{pattern: (shown, maximum)} from `PATTERN shown/maximum  # reason`.

    Both numbers are pinned: a waiver covers the gap that was reviewed, not
    the command. A malformed line or one without a reason is refused."""
    out = {}
    if not path or not os.path.exists(path):
        return out
    with open(path, encoding="utf-8") as fh:
        for no, line in enumerate(fh, 1):
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            m = re.fullmatch(r"(\S+)\s+(\d+)/(\d+)\s+#\s*\S.*", line.strip())
            if not m or m.group(1) in out:
                sys.exit(f"error: {path}:{no}: expected one `PATTERN "
                         f"shown/maximum  # reason` per command")
            out[m.group(1)] = (int(m.group(2)), int(m.group(3)))
    return out


def argument_drift(maxima, wiki_dir, waivers, allow=frozenset()):
    """(missing, too_many, undeclared, placeholders, stale, not_plain).

    missing      [(pattern, shown, maximum)] -- shown is the most any row shows
    too_many     [(written command, shown, maximum)] -- an Example the firmware
                 refuses with -108
    undeclared   [pattern] live, no SCPI_MAXP, and not a placeholder: UNCHECKED
    placeholders [pattern] SCPI_NotImplemented rows, which read nothing
    stale        [pattern] waivers that no longer describe the gap they name
    not_plain    [(written command, line)] an Example line that is not one
                 plain use of the row's command
    A row whose command is not registered, or declares no maximum, is skipped.
    """
    shown, too_many, not_plain = {}, set(), set()
    for cmd, row, hdr in _iter_command_rows(wiki_dir):
        # The FIRST accepting registration is the one libscpi dispatches to.
        hit = next((x for x in maxima if is_form_of(cmd, x[0])), None)
        if hit is None or hit[2] is None:
            continue
        pat, _cb, most = hit
        best = shown.setdefault(pat, 0)
        for i, cell in enumerate(split_row(row)):
            if i == 0 or not (i < len(hdr) and hdr[i].startswith("example")):
                # A use the firmware refuses, quoted in the text, is not an
                # error, and it documents nothing.
                best = max([best] + [n for head, n in text_uses(cell, i == 0)
                                     if n <= most and is_form_of(head, pat)])
                continue
            for line in example_lines(cell):
                use = plain_use(line)
                if use is None or not is_form_of(use[0], pat):
                    not_plain.add((cmd, line))
                    continue
                if use[1] > most:
                    too_many.add((cmd, use[1], most))
                best = max(best, min(use[1], most))
        shown[pat] = best

    missing, undeclared, placeholders, used = [], [], [], set()
    for pat, cb, most in maxima:
        if most is None:
            (placeholders if cb == PLACEHOLDER_CALLBACK
             else undeclared).append(pat)
        elif pat in shown and pat not in allow and shown[pat] < most:
            if waivers.get(pat) == (shown[pat], most):
                used.add(pat)
            else:
                missing.append((pat, shown[pat], most))
    stale = sorted(set(waivers) - used - {p for p, _s, _m in missing})
    return (sorted(set(missing)), sorted(too_many), sorted(set(undeclared)),
            sorted(set(placeholders)), stale, sorted(not_plain))


def print_argument_drift(drift, waiver_path, scheduled):
    """Print argument_drift()'s result; return True if it must fail the run."""
    missing, too_many, undeclared, placeholders, stale, not_plain = drift
    print(f"no declared maximum      : {len(placeholders)} placeholder(s) "
          f"({PLACEHOLDER_CALLBACK}), arguments not checked")
    for pat in placeholders:
        print(f"    {pat}")
    print("    (nor are those of a row for a command that is not registered)")
    if undeclared:
        print(f"\n::error::{len(undeclared)} command(s) declare no SCPI_MAXP, "
              f"so their wiki arguments CANNOT be checked (#1196):")
        for pat in undeclared:
            print(f"    {pat}")
        print("\n  Run tools/lint/scpi_param_bound.py; it computes the maximum.")
    if missing:
        print(f"\n::error::{len(missing)} command(s) accept an argument the "
              f"wiki does not show (#1196):")
        for pat, n, most in missing:
            which = (f"argument {most} of {most} is" if most == n + 1
                     else f"arguments {n + 1} to {most} of {most} are")
            print(f"    {pat}: accepts up to {most}, the row shows {n}; "
                  f"{which} in neither the example nor the text")
        print("\n  Write a use that shows it: in the Example cell, or in the")
        print("  text as `CMD <a>[,<b>]` in backticks. If the callback reads it")
        print(f"  only to refuse it, waive it with a reason in {waiver_path}.")
    if not_plain:
        print(f"\n::error::{len(not_plain)} Example line(s) are not one plain "
              f"use of the row's command, so this check cannot count them:")
        for cmd, line in not_plain:
            print(f"    {cmd}: {line}")
        print('\n  Write exactly one command per line, for example:\n'
              '    SYST:COMM:I2C:TRAN? 72,"00",2\n'
              '  An argument is a "string", a number (72, -0.5, #H48), a word or'
              '\n  a <placeholder>. Separate two examples with <br>, put notes'
              ' and\n  replies in the description, and write - for no example.')
    # Ordering, as for ghosts in main(): the wiki is pushed before the PR that
    # adds an argument (or drops a waiver) merges, so on main both of these can
    # be the process working. A scheduled run only warns.
    level = "warning" if scheduled else "error"
    if too_many:
        print(f"\n::{level}::{len(too_many)} wiki example(s) send more "
              f"arguments than the command accepts; the device answers -108:")
        for cmd, n, most in too_many:
            print(f"    {cmd}: the example sends {n}, the maximum is {most}")
    if stale:
        print(f"\n::{level}::{len(stale)} waiver(s) in {waiver_path} no longer "
              f"match; remove or correct them:")
        for pat in stale:
            print(f"    {pat}")
    return bool(missing or undeclared or not_plain
                or ((too_many or stale) and not scheduled))


def load_allowlist(path):
    if not path or not os.path.exists(path):
        return set()
    out = set()
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            line = line.split("#", 1)[0].strip()
            if line:
                out.add(line)
    return out


SELF_TEST_CASES = [
    # (written, pattern, expected, why this case exists)
    ("SYSTem:DEVice:NAME", "SYSTem:DEVice:NAME", True, "full form"),
    ("SYST:DEV:NAME", "SYSTem:DEVice:NAME", True, "caps-only form"),
    ("CONF:ADC:OBDiag", "CONFigure:ADC:OBDiag", True,
     "mixed prefix -- the wiki writes this, and comparing against only the "
     "full and caps-only forms missed it"),
    ("SYSTem:DEVice:NAME", "SYSTem:DEVice:NAME?", False,
     "a setter must not vouch for its query: LAN:DNS1 is registered and "
     "LAN:DNS1? is not"),
    ("SYSTem:DEVice:NAME?", "SYSTem:DEVice:NAME", False, "nor the reverse"),
    ("SYSTem:DEVice:NAME", "SYSTem:DEVice:NAME:SAVE", False,
     "a parent must not be matched by its child"),
    ("SYST:DEV:NAM", "SYSTem:DEVice:NAME", False, "dropped a mandatory capital"),
    ("AvNET", "AvNETType", False,
     "capitals are not contiguous here (A, NET, T), so a length test wrongly "
     "accepted this five-character prefix"),
    ("AvNETType", "AvNETType", True, "the full node still matches"),
    ("CONFig:ADC:OBDiag", "CONFigure:ADC:OBDiag", False,
     "libscpi accepts only the full node or the short form -- `CONFig` is "
     "neither, and the device answers -113 for it (utils.c:478 matchPattern, "
     "compareStr requires equal lengths). The prose rule in CLAUDE.md is "
     "looser than the shipped matcher; the matcher is the authority"),
    ("SYSTe:DEVic:NAME", "SYSTem:DEVice:NAME", False,
     "same rule, every node: a mid-length prefix is not a legal spelling"),
    ("help", "HELP", True, "case-insensitive"),
    ("*RST", "*RST", True, "IEEE common command"),
    ("*RS", "*RST", False, "dropped a mandatory capital of an IEEE command"),
]


# (pattern, expect_short_violation, why). Each `pattern` is fed to
# `style_violations` as a singleton set, exactly as a real live-pattern set
# would be -- a colon-free entry exercises S1 on one bare node, a colon-full
# one exercises it inside a real multi-node shape.
STYLE_S1_CASES = [
    ("CONFigure", False, "short CONF, the ordinary mixed-case shape"),
    ("ADC", False, "all-caps, short form is the node itself -- must not "
     "fire just because there is no lowercase tail"),
    ("BQ", False, "shortest legal all-caps node on the real table; pins "
     "that a 2-character short form is INCLUSIVE, not a strict '>'"),
    ("*IDN", False, "IEEE common command -- the leading '*' needs no "
     "special-case handling, `_short_form` already treats it as any other "
     "non-lowercase character"),
    ("chanCALM", True, "the #907 defect itself: starts lowercase, short "
     "form is empty -- which does NOT mean only the 8-character full "
     "spelling is ever legal, it means the node ALSO matches the empty "
     "string (the degenerate `CONF:ADC:` header used to dispatch here)"),
    ("CHANCALM", False, "the #907 fix: all-caps, one legal spelling, "
     "honestly declared as such"),
    ("Foobar", True, "1-character short form 'F' -- typeable but "
     "identifies nothing; the ticket's own red-case example"),
    ("A::B", True, "an `A::B` typo yields an empty middle node; must be "
     "reported, not crash and not silently pass"),
    ("SYSTem:StartStreamData", True, "the #324 legacy alias -- its "
     "1-character short form 'S' is a real violation that S1 must see "
     "BEFORE the allowlist is applied by the caller"),
]

# (pattern_a, pattern_b, expect_ambiguous, why). Each pair is fed to
# `style_violations` as a two-element set.
STYLE_S2_CASES = [
    ("SYSTem:StartStreamData", "SYSTem:StopStreamData", True,
     "both accept the shared short form SYST:S; findCommandHeader "
     "(parser.c:177) takes the first table match, so SYST:S silently "
     "STARTS a stream rather than stopping one -- pre-existing, #324, "
     "tracked as #1035"),
    ("SYSTem:STReam:START", "SYSTem:STReam:STOP", False,
     "the canonical replacement pair -- START/STOP are both all-caps with "
     "distinct spellings, must NOT be flagged"),
    ("CONFigure:ADC:CHANnel", "CONFigure:ADC:CHANcalm", True,
     "pins that S2 would have caught the #907 ticket's OWN proposed "
     "respelling (CHANcalm collides with CHANnel's short form CHAN) -- the "
     "reason that shape was rejected in favour of all-caps CHANCALM"),
    ("SYSTem:DEVice:NAME", "SYSTem:DEVice:NAME?", False,
     "a setter and its query must never be treated as sharing a spelling"),
]


def _self_test_style():
    """Check S1/S2 against their known cases, then a vacuity guard.

    The vacuity guard is required, not optional: without it, a typo that
    silently widens `STYLE_ALLOWLIST`, or an S1/S2 that never fires at all,
    would leave `--style-only` green on the real table while establishing
    nothing -- the same failure class `scpi_claim_path.py --self-test`
    guards against for its own gate.

    Two further cases at the end drive `main()` itself and pin that the S1
    and S2 verdicts -- not just `style_violations()`'s raw return, which the
    cases above already check -- reach the exit code. See their own comment
    for why: this is the round-4 finding, the sharpest of the three
    adversarial-audit rounds against this branch.
    """
    import contextlib
    import io
    import tempfile
    failures = 0
    for pattern, expected, why in STYLE_S1_CASES:
        short_v, _ = style_violations({pattern})
        got = any(p == pattern for p, _n in short_v)
        if got != expected:
            failures += 1
            print(f"  FAIL style S1({pattern!r}) violation={got}, "
                  f"expected {expected} -- {why}")
    for a, b, expected, why in STYLE_S2_CASES:
        _, ambig = style_violations({a, b})
        got = any(a in pair and b in pair for pair, _sp in ambig)
        if got != expected:
            failures += 1
            print(f"  FAIL style S2({a!r}, {b!r}) ambiguous={got}, "
                  f"expected {expected} -- {why}")

    cases = len(STYLE_S1_CASES) + len(STYLE_S2_CASES)

    # Vacuity guard: over the REAL current table, with the allowlist
    # EMPTIED, S1/S2 must report EXACTLY the four known #324 aliases and
    # the one known ambiguous pair between them -- no more, no less. This
    # is skipped (not failed) when no real command table is available,
    # e.g. --self-test invoked with a --scpi path that does not exist.
    scpi_c = "firmware/src/services/SCPI/SCPIInterface.c"
    if os.path.exists(scpi_c):
        cases += 1
        live, _commented, _live_list = registered_patterns(scpi_c)
        short_v, ambig = style_violations(live)
        short_pats = {p for p, _n in short_v}
        if short_pats != STYLE_ALLOWLIST:
            failures += 1
            extra = short_pats - STYLE_ALLOWLIST
            missing = STYLE_ALLOWLIST - short_pats
            print(f"  FAIL style vacuity guard: unfiltered S1 violations on "
                  f"the real table are {sorted(short_pats)}, expected "
                  f"exactly the 4 allowlisted aliases. Unexpected: "
                  f"{sorted(extra)}. Missing: {sorted(missing)}.")
        ambig_pairs_only = {pair for pair, _sp in ambig}
        expected_pair = tuple(sorted({"SYSTem:StartStreamData",
                                       "SYSTem:StopStreamData"}))
        if ambig_pairs_only != {expected_pair}:
            failures += 1
            print(f"  FAIL style vacuity guard: unfiltered S2 ambiguous "
                  f"pairs on the real table are {sorted(ambig_pairs_only)}, "
                  f"expected exactly {{{expected_pair}}}.")

    # The S1/S2 verdict must reach main()'s exit code, not just
    # style_violations()'s raw return -- which every case above checks
    # directly, bypassing print_style_violations()/main() entirely.
    #
    # The round-3 adversarial audit against this branch reproduced exactly
    # this hole by mutating print_style_violations's own combined return:
    #
    #     return bool(short_v or ambig or dup or domain)
    #     ->    return bool(dup or domain)
    #
    # Under that mutation the self-test as it stood then (14 matcher + 3
    # end-to-end + 14 style + 3 duplicate-pattern + 6 domain-guard + 2
    # style-only-entry cases) passed IN FULL at exit 0, while a real
    # lowercase-start violation (`CONFigure:ADC:chanBADnode`) went from exit
    # 1 to exit 0 -- because `_self_test_style_only_entry` drives `main()`
    # over a ZERO-violation table, so it only proves `self_test()` itself is
    # invoked and honoured, not that a real S1/S2 finding survives to the
    # exit code. `duplicate_pattern_violations` and `domain_violations`
    # already got this exact protection, one round each
    # (`_self_test_duplicate_patterns`'s case 3, `_self_test_domain_guard`'s
    # case 4, each added after a review found the identical hole for that
    # detector); S1 and S2 -- the two original #907 detectors this whole
    # file exists for -- never did, which is the asymmetry the round-3 audit
    # named as the sharpest finding of the three rounds.
    #
    # Each synthetic table below isolates ONE detector, so a mutation that
    # drops either half of the `or` chain is caught by the matching case
    # regardless of which half survives:
    #   - the S1 table's sole registration's violating node ("chanCALM") has
    #     an empty short form (starts lowercase) and cannot collide with
    #     anything -- nothing else is registered -- so S2 stays silent and
    #     only S1 can be firing.
    #   - the S2 table's pair both pass S1 individually (CONF/ADC/CHAN are
    #     each >=2 characters) but share the spelling CONF:ADC:CHAN, so only
    #     S2 can be firing.
    cases += 2
    for src, label in (
        ('const scpi_command_t scpi_commands[] = {\n'
         '    {.pattern = "SYSTem:chanCALM", .callback = SCPI_A,},\n'
         '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n',
         "S1 short-form-only"),
        ('const scpi_command_t scpi_commands[] = {\n'
         '    {.pattern = "CONFigure:ADC:CHANnel", .callback = SCPI_A,},\n'
         '    {.pattern = "CONFigure:ADC:CHANcalm", .callback = SCPI_B,},\n'
         '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n',
         "S2 ambiguous-pair-only"),
    ):
        with tempfile.TemporaryDirectory() as d:
            c = os.path.join(d, "scpi.c")
            with open(c, "w", encoding="utf-8") as fh:
                fh.write(src)
            global self_test
            real_self_test = self_test
            argv_saved = sys.argv

            def _spy_pass():
                return 0

            try:
                self_test = _spy_pass
                sys.argv = ["scpi_wiki_sync.py", "--style-only", "--scpi", c]
                with contextlib.redirect_stdout(io.StringIO()):
                    rc = main()
            finally:
                self_test = real_self_test
                sys.argv = argv_saved
        if rc == 0:
            failures += 1
            print(f"  FAIL {label} verdict wiring: main() --style-only "
                  f"returned 0 on a table with only a {label} violation -- "
                  f"the finding was computed but discarded somewhere "
                  f"between style_violations() and the exit code")

    return cases, failures


def _self_test_duplicate_patterns():
    """Pin the S3 finding from PR #1036's own adversarial audit.

    `registered_patterns()` used to hand S1/S2 only the deduplicated `live`
    SET, so two registrations sharing one exact `.pattern` string -- with
    DIFFERENT callbacks -- collapsed into a single element before either
    check ever saw the table. `spelling_owners` (`style_violations`) then
    counted one owner for every spelling that pattern produces, and S2
    reported nothing, even though `findCommandHeader` (parser.c:177) returns
    on the FIRST table match and the second row is silently dead regardless
    of what its callback does.

    Case 1 drives the real pipeline -- `registered_patterns()` ->
    `duplicate_pattern_violations()` -- over a synthetic table where the same
    pattern string is registered under two DIFFERENT callbacks, proving the
    detector needs (and uses) no callback comparison to catch it: this is
    the exact shape the audit's finding described, run end to end rather than
    against a hand-built list.

    Case 2 mirrors `_self_test_style`'s real-table vacuity guard: on the live
    SCPIInterface.c table the detector must run to completion and report
    ZERO duplicates (294 registrations, `sort | uniq -d` over `.pattern`
    fields is empty, verified 2026-09-11). Unlike S1/S2's vacuity guard --
    which pins four KNOWN pre-existing violations, so a detector gone silent
    changes the count -- there is no live duplicate to demand here, so this
    case alone cannot prove the detector still fires; that proof is case 1.
    What this case pins is that the real `registered_patterns()` ->
    `duplicate_pattern_violations()` path executes against the real table
    without raising and agrees with the known-clean state, so a future
    regression that leaves duplicates in the real table does not go
    unnoticed either. Skipped (not failed) when no real command table is
    available, matching `_self_test_style`'s own vacuity guard.

    Case 3 pins that the S3 verdict actually SURVIVES to `main()`'s exit
    code -- not just that `duplicate_pattern_violations()` computes the
    right list (case 1 already proves that). An opus review of this fix
    found that cases 1/2 alone leave a hole exactly one frame out: nothing
    stopped `print_style_violations`'s `return bool(short_v or ambig or dup)`
    from being written as `return bool(short_v or ambig)` (silently
    dropping `dup`), or `load_and_check_style`'s `style_dup` from being
    computed and never returned -- either mutation leaves case 1 and case 2
    both green while `--style-only` prints the S3 error block and still
    exits 0. That is the exact "called but the result is discarded" class
    `_self_test_style_only_entry` already exists to catch for `self_test()`
    itself, one channel over. This drives `main()` itself with
    `--style-only` on the duplicate-pattern table from case 1 and asserts a
    non-zero exit, using the same module-level `self_test` spy
    `_self_test_style_only_entry` uses -- required so `main()`'s own
    unconditional `self_test()` call does not recurse back into this
    function.
    """
    import contextlib
    import io
    import tempfile
    cases, failures = 2, 0  # case 1 (detector) + case 3 (verdict wiring)

    src = ('const scpi_command_t scpi_commands[] = {\n'
           '    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_A,},\n'
           '    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_B,},\n'
           '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n')
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "scpi.c")
        with open(c, "w", encoding="utf-8") as fh:
            fh.write(src)
        _live, _commented, live_list = registered_patterns(c)
        dup = duplicate_pattern_violations(live_list)
        if dup != ["SYSTem:DEVice:NAME"]:
            failures += 1
            print(f"  FAIL S3 duplicate-pattern: a pattern registered twice "
                  f"under two DIFFERENT callbacks reported {dup!r}, expected "
                  f"['SYSTem:DEVice:NAME'] -- the second registration is "
                  f"unreachable (findCommandHeader takes the first table "
                  f"match) regardless of what its callback does")

        # Case 3: the verdict must reach main()'s exit code, not just the
        # printed diagnostic.
        global self_test
        real_self_test = self_test
        argv_saved = sys.argv

        def _spy_pass():
            return 0

        try:
            self_test = _spy_pass
            sys.argv = ["scpi_wiki_sync.py", "--style-only", "--scpi", c]
            with contextlib.redirect_stdout(io.StringIO()):
                rc = main()
        finally:
            self_test = real_self_test
            sys.argv = argv_saved
        if rc == 0:
            failures += 1
            print("  FAIL S3 verdict wiring: main() --style-only returned 0 "
                  "on a table with a duplicate pattern -- the S3 finding was "
                  "computed but discarded somewhere between "
                  "duplicate_pattern_violations() and the exit code")

    scpi_c = "firmware/src/services/SCPI/SCPIInterface.c"
    if os.path.exists(scpi_c):
        cases += 1
        _live, _commented, live_list = registered_patterns(scpi_c)
        dup = duplicate_pattern_violations(live_list)
        if dup:
            failures += 1
            print(f"  FAIL S3 vacuity guard: the real command table has "
                  f"duplicate pattern string(s) {dup!r} -- "
                  f"findCommandHeader silently drops every registration "
                  f"after the first one.")
    return cases, failures


# (pattern, expect_violation, why). Each `pattern` is fed to
# `domain_violations` as a singleton set, exactly as a real live-pattern set
# would be.
DOMAIN_CASES = [
    ("SYSTem:DEVice:NAME", False,
     "the ordinary shape -- letters, digits, ':' separators only"),
    ("*IDN?", False,
     "leading '*' and trailing '?' are both inside the modelled domain -- "
     "one of the real table's own IEEE common commands"),
    ("SYSTem:DEVice:NAME#", True,
     "libscpi's matchPattern strips a trailing '#' repeat-count suffix and "
     "accepts the spelling without it too (utils.c:478) -- S1/S2/S3 "
     "split on ':' only and would treat '#' as an ordinary letter"),
    ("SYSTem:DEVice[:NAME]", True,
     "libscpi's matchCommand expands a '[...]' optional node into multiple "
     "accepted spellings -- S1/S2/S3 would treat '[' and ']' as ordinary "
     "letters"),
]


def _self_test_domain_guard():
    """Pin the domain-guard finding from PR #1036's SECOND adversarial audit
    round -- one level over S1/S2/S3.

    S1/S2/S3 (`style_violations`, `duplicate_pattern_violations`) tokenize a
    pattern by splitting on ':' and treating every other character as an
    ordinary letter. libscpi's own parser does not: `matchPattern`
    (utils.c:478) strips a trailing '#' repeat-count suffix and defers
    to `compareStrAndNum`, which ALSO accepts the spelling with that suffix
    omitted, and `matchCommand` expands a '[...]' optional node into
    multiple accepted spellings. A pattern using either construct could
    collide with another registration at the parser -- winning or losing in
    `findCommandHeader` by table order -- while every check above prints
    clean, because none of them knows '#'/'['/']' is anything other than an
    ordinary character.

    Case 1/2 (via `DOMAIN_CASES`) drive `domain_violations` directly against
    synthetic single-pattern sets carrying each construct, proving the
    detector fires on both -- and does NOT fire on the ordinary shapes
    (plain node, and the real table's own leading-'*'/trailing-'?' IEEE
    common-command shape), which is the vacuity check for false positives.

    Case 3 is the real-table vacuity guard mirroring `_self_test_style`'s
    and `_self_test_duplicate_patterns`'s own: on the live SCPIInterface.c
    table, `domain_violations` must report NOTHING (294 registrations,
    characters in use are letters, digits, ':', a trailing '?', and a
    leading '*' on 13 IEEE common commands -- `*CLS *ESE *ESE? *ESR? *IDN?
    *OPC *OPC? *RST *SRE *SRE? *STB? *TST? *WAI`, all verified individually
    clean; measured 2026-09-11. An earlier count of 8 missed the five
    trailing entries -- corrected here after an opus review caught it, and
    noted since the guard's own vacuity claim must not repeat a miscount).
    If this ever fires, the domain was mis-specified against what actually
    ships and must be widened to match it, not loosened until it passes.

    Case 4 pins that the finding actually SURVIVES to `main()`'s exit code,
    not just that `domain_violations()` computes the right list (case 1
    already proves that) -- the exact "computed but discarded before the
    exit code" hole an opus review found one round earlier on this same
    file, for S3's own verdict wiring (see `_self_test_duplicate_patterns`'s
    case 3). This drives `main()` itself with `--style-only` on a table
    carrying the '#' pattern from case 1 and asserts a NON-ZERO exit, using
    the same module-level `self_test` spy `_self_test_duplicate_patterns`
    and `_self_test_style_only_entry` use -- required so `main()`'s own
    unconditional `self_test()` call does not recurse back into this
    function.
    """
    import contextlib
    import io
    import tempfile
    cases, failures = len(DOMAIN_CASES), 0  # cases 1/2 folded into the table

    for pattern, expected, why in DOMAIN_CASES:
        v = domain_violations({pattern})
        got = any(p == pattern for p, _c in v)
        if got != expected:
            failures += 1
            print(f"  FAIL domain guard({pattern!r}) violation={got}, "
                  f"expected {expected} -- {why}")

    # Case 3: real-table vacuity guard.
    scpi_c = "firmware/src/services/SCPI/SCPIInterface.c"
    if os.path.exists(scpi_c):
        cases += 1
        live, _commented, _live_list = registered_patterns(scpi_c)
        v = domain_violations(live)
        if v:
            failures += 1
            print(f"  FAIL domain guard vacuity: the real command table has "
                  f"pattern(s) outside the checker's modelled domain "
                  f"{v!r} -- if this syntax is genuinely shipping, S1/S2/S3 "
                  f"need a real extension, not a loosened guard.")

    # Case 4: the verdict must reach main()'s exit code under --style-only.
    cases += 1
    src = ('const scpi_command_t scpi_commands[] = {\n'
           '    {.pattern = "SYSTem:DEVice:NAME#", .callback = SCPI_A,},\n'
           '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n')
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "scpi.c")
        with open(c, "w", encoding="utf-8") as fh:
            fh.write(src)
        global self_test
        real_self_test = self_test
        argv_saved = sys.argv

        def _spy_pass():
            return 0

        try:
            self_test = _spy_pass
            sys.argv = ["scpi_wiki_sync.py", "--style-only", "--scpi", c]
            with contextlib.redirect_stdout(io.StringIO()):
                rc = main()
        finally:
            self_test = real_self_test
            sys.argv = argv_saved
        if rc == 0:
            failures += 1
            print("  FAIL domain guard verdict wiring: main() --style-only "
                  "returned 0 on a table with a '#' pattern -- the domain "
                  "guard finding was computed but discarded somewhere "
                  "between domain_violations() and the exit code")
    return cases, failures


def _self_test_style_only_entry():
    """Pin that `main()`'s `--style-only` branch runs `self_test()` first.

    Qodo review on #907 (PR #1036) found `main()` returned through the
    `args.style_only` branch straight into `load_and_check_style()` --
    never reaching `self_test()`, so the vacuity guard above (and every
    other self-test case) was silently skipped in this mode even though the
    `--wiki` path's `if self_test() != 0: return 1` runs it unconditionally.
    A regression that made S1/S2 stop reporting anything would leave
    `--style-only` green -- exactly the "check that cannot fail" class this
    guard is supposed to prevent, just one call frame further out.

    This does not read the source for the fix (that is what let the bug
    ship in the first place); it drives `main()` itself with `--style-only`
    on `sys.argv`, with the module-level `self_test` name swapped for a spy,
    and checks two things a bare "was it called" assertion would not:

    1. `self_test()` (the spy) is actually invoked from the `--style-only`
       branch, not only from the `--wiki` branch.
    2. A non-zero `self_test()` result actually stops `main()` from
       returning 0 -- so a future regression that calls `self_test()` but
       discards its return value (as easy a mistake as never calling it)
       still fails this case instead of reading as fixed.
    """
    import contextlib
    import io
    import tempfile
    global self_test
    real_self_test = self_test
    argv_saved = sys.argv
    failures = 0
    cases = 2

    # A minimal but valid table -- real enough that main()'s style scan
    # (which runs after the spy, on a genuine self_test() pass) has
    # something to load without touching the real firmware source or cwd.
    src = ('const scpi_command_t scpi_commands[] = {\n'
           '    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_A,},\n'
           '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n')
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "scpi.c")
        with open(c, "w", encoding="utf-8") as fh:
            fh.write(src)

        # (1) self_test() must be CALLED from the --style-only branch.
        calls = []

        def _spy_pass():
            calls.append(True)
            return 0

        try:
            self_test = _spy_pass
            sys.argv = ["scpi_wiki_sync.py", "--style-only", "--scpi", c]
            with contextlib.redirect_stdout(io.StringIO()):
                main()
        finally:
            self_test = real_self_test
            sys.argv = argv_saved
        if not calls:
            failures += 1
            print("  FAIL style-only entry: main() did not call self_test() "
                  "from the --style-only branch -- the --wiki path's "
                  "`if self_test() != 0: return 1` guard is skipped here, "
                  "so a broken S1/S2 detector would leave --style-only "
                  "green")

        # (2) a non-zero self_test() result must stop main() from
        # returning 0 -- catches "called but ignored", not just "never
        # called".
        def _spy_fail():
            return 1

        try:
            self_test = _spy_fail
            sys.argv = ["scpi_wiki_sync.py", "--style-only", "--scpi", c]
            with contextlib.redirect_stdout(io.StringIO()):
                rc = main()
        finally:
            self_test = real_self_test
            sys.argv = argv_saved
        if rc == 0:
            failures += 1
            print("  FAIL style-only entry: main() returned 0 from "
                  "--style-only even though self_test() reported failure -- "
                  "the return value must gate execution, not just be "
                  "called")

    return cases, failures


def _self_test_wiki_entry():
    """Pin that a #907 violation reaching `print_style_violations()` through
    the `--wiki` entry path also reaches `main()`'s exit code -- not just
    through `--style-only`.

    Round-3's adversarial audit named this as the second of the round-4
    family: EVERY case in this file that drives `main()` end to end
    (`_self_test_duplicate_patterns`'s case 3, `_self_test_domain_guard`'s
    case 4, `_self_test_style_only_entry`, and the two new cases at the end
    of `_self_test_style` above) uses `--style-only`. None drove `--wiki` --
    which is the path CI actually runs
    (`.github/workflows/scpi-wiki-sync.yml`). `--style-only` and `--wiki`
    call `print_style_violations(short_v, ambig, dup, domain)` from two
    DIFFERENT call sites in `main()` with the same four POSITIONAL
    arguments; a regression isolated to just the `--wiki` call site --
    dropping ANY ONE of the four arguments there, or short-circuiting
    `style_violated` on that path -- would leave every `--style-only`-driven
    case in this file green while CI itself stayed silently broken, because
    the live table itself is clean and would never trip
    `undocumented`/`ghosts` on its own.

    ONE table per detector, not one table covering all four: because the
    four arguments are positional, a table whose only violation is (say)
    domain proves the `style_domain` argument reaches the exit code through
    `--wiki`, but says nothing about `style_short`/`style_ambig`/`style_dup`
    -- a regression dropping any of THOSE from the same call site would
    still pass a domain-only case. Confirmed by mutation: dropping
    `style_short`/`style_ambig` (individually, or together) from the
    `--wiki` call is caught ONLY by the S1/S2 cases below, not by the S3 or
    domain cases -- each of the four sub-cases is independently necessary.

    Each synthetic `--scpi` table carries exactly one violation, isolated
    the same way the case in `_self_test_style` above and
    `_self_test_duplicate_patterns`/`_self_test_domain_guard` isolate theirs
    -- see those for the per-pattern reasoning. Each table's synthetic
    `--wiki` clone documents every one of its live patterns by exact
    spelling, so `undocumented` and `ghosts` are both empty and the only
    possible reason for a non-zero exit is the style gate itself. Spies only
    `self_test`, as every other main()-driving case here does, drives
    `main()` with `--wiki` (not `--style-only`), and asserts a non-zero
    exit.
    """
    import contextlib
    import io
    import tempfile

    # Each row declares its maximum, so the argument check (#1196 part 2) is
    # clean too and cannot be what makes these exit non-zero.
    wiki_entry_cases = (
        ('    {.pattern = "SYSTem:chanCALM", .callback = SCPI_A, .tag = SCPI_MAXP(0),},\n',
         ("SYSTem:chanCALM",), "S1"),
        ('    {.pattern = "CONFigure:ADC:CHANnel", .callback = SCPI_A, .tag = SCPI_MAXP(0),},\n'
         '    {.pattern = "CONFigure:ADC:CHANcalm", .callback = SCPI_B, .tag = SCPI_MAXP(0),},\n',
         ("CONFigure:ADC:CHANnel", "CONFigure:ADC:CHANcalm"), "S2"),
        ('    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_A, .tag = SCPI_MAXP(0),},\n'
         '    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_B, .tag = SCPI_MAXP(0),},\n',
         ("SYSTem:DEVice:NAME",), "S3"),
        ('    {.pattern = "SYSTem:DEVice:NAME#", .callback = SCPI_A, .tag = SCPI_MAXP(0),},\n',
         ("SYSTem:DEVice:NAME#",), "domain guard"),
    )
    cases, failures = len(wiki_entry_cases), 0

    for rows_c, wiki_cmds, label in wiki_entry_cases:
        src = ('const scpi_command_t scpi_commands[] = {\n' + rows_c +
               '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n'
               '};\n')
        with tempfile.TemporaryDirectory() as d:
            c = os.path.join(d, "scpi.c")
            with open(c, "w", encoding="utf-8") as fh:
                fh.write(src)
            wiki = os.path.join(d, "wiki")
            os.makedirs(wiki)
            with open(os.path.join(wiki, "01.md"), "w", encoding="utf-8") as fh:
                fh.write("| SCPI Command | Description |\n| -- | -- |\n")
                for cmd in wiki_cmds:
                    fh.write(f"| {cmd} | x |\n")
            allow = os.path.join(d, "empty-allow.txt")
            with open(allow, "w", encoding="utf-8"):
                pass  # deliberately empty -- no pattern here is allowlisted

            global self_test
            real_self_test = self_test
            argv_saved = sys.argv

            def _spy_pass():
                return 0

            try:
                self_test = _spy_pass
                sys.argv = ["scpi_wiki_sync.py", "--wiki", wiki, "--scpi", c,
                            "--allow", allow, "--arg-waivers", allow]
                with contextlib.redirect_stdout(io.StringIO()):
                    rc = main()
            finally:
                self_test = real_self_test
                sys.argv = argv_saved
        if rc == 0:
            failures += 1
            print(f"  FAIL wiki entry ({label}): main() --wiki returned 0 "
                  f"on a table whose only violation is {label} and whose "
                  f"wiki rows otherwise fully document it "
                  f"(undocumented/ghosts both empty) -- no self-test case "
                  f"drove the --wiki call site before these, so a "
                  f"regression isolated to it (dropping this category's "
                  f"argument from the --wiki call to "
                  f"print_style_violations, or discarding style_violated on "
                  f"that path) could not have been caught, even though "
                  f"--wiki is the path CI actually runs")
    return cases, failures


def _self_test_diagnostics_stdout():
    """Pin that `print_style_violations()` actually PRINTS each category's
    named pattern/construct to stdout -- not just that its combined boolean
    return reaches the exit code, which every verdict-wiring case in this
    file (S3's case 3, the domain guard's case 4, S1/S2's two cases, and
    `_self_test_wiki_entry` above) already pins.

    Round-3's adversarial audit named this as the third of the round-4
    family. A regression that silences ONE category's print block (e.g.
    rewriting `if short_v:` to `if False and short_v:`) while a DIFFERENT
    category still has a violation leaves the combined
    `bool(short_v or ambig or dup or domain)` verdict -- and therefore every
    exit-code-only case above -- completely unchanged, because the other
    category's violation still makes the OR true. The diagnostic naming the
    actual offending pattern is what a human reads to go fix the problem; if
    it silently stops printing, the gate still fails the build but tells
    nobody why, which is a real regression this file has never had a case
    for.

    Feeds all FOUR categories (S1, S2, S3, domain guard) to
    `print_style_violations()` at once, each carrying a distinct, uniquely
    identifiable synthetic pattern string, and asserts each pattern's own
    line is present in the captured stdout. Because all four are non-empty
    simultaneously, silencing any ONE category's print block cannot be
    masked by the others going quiet too -- each category's own presence in
    the output is checked independently.
    """
    import contextlib
    import io

    short_v = [("SYSTem:StdoutS1Case", "StdoutS1Case")]
    ambig = [(("SYSTem:StdoutS2CaseA", "SYSTem:StdoutS2CaseB"),
              ["STDOUTS2CASE"])]
    dup = ["SYSTem:StdoutS3Case"]
    domain = [("SYSTem:StdoutDomainCase#",
               "'#' repeat-count suffix (matchPattern strips it and also "
               "accepts the spelling without it)")]

    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        print_style_violations(short_v, ambig, dup, domain)
    out = buf.getvalue()

    # The two S2 patterns are checked as separate needles, not the joined
    # "A <-> B" string print_style_violations happens to emit today -- a
    # needle baking in that separator would fail on a purely cosmetic
    # formatting change even though both pattern names are still printed,
    # which is not the regression this case exists to catch.
    checks = [
        ("SYSTem:StdoutS1Case", "S1 (short-form) diagnostic"),
        ("SYSTem:StdoutS2CaseA", "S2 (ambiguous-pair) diagnostic (pattern A)"),
        ("SYSTem:StdoutS2CaseB", "S2 (ambiguous-pair) diagnostic (pattern B)"),
        ("SYSTem:StdoutS3Case", "S3 (duplicate-pattern) diagnostic"),
        ("SYSTem:StdoutDomainCase#", "domain-guard diagnostic"),
    ]
    cases, failures = len(checks), 0
    for needle, why in checks:
        if needle not in out:
            failures += 1
            print(f"  FAIL diagnostics-stdout: {why} for {needle!r} did not "
                  f"reach stdout -- a category's print block can be "
                  f"silenced while the combined return value (and therefore "
                  f"the exit code) stays correct, because another "
                  f"category's violation is still present")
    return cases, failures


def _self_test_callbacks():
    """Pin the #1196 callback-name check through the `--wiki` entry path.

    Before it, the callback was captured by `_REGISTRATION` and then discarded,
    so a wiki row naming a function that does not exist passed (297 registered
    / 309 rows, exit 0, with `NETType` pointing at `SCPI_LANNetTypeGet`).

    Each case drives `main()` with `--wiki` over a synthetic one-command table
    whose pattern IS documented (undocumented/ghosts/style all empty), so the
    exit code is the callback check's alone. Cases:
      - the registered callback                -> 0
      - an abbreviated command + same callback -> 0 (the matcher, not spelling)
      - the callback with trailing prose       -> 0 (only the name is read)
      - a callback that does not exist         -> non-zero (the #1196 repro)
      - an EMPTY cell in a callback column     -> non-zero
      - a table WITHOUT the column             -> 0 (nothing is invented)
      - a spelling two patterns accept must name the FIRST (direct call)
    """
    import contextlib
    import io
    import tempfile

    c_src = ('const scpi_command_t scpi_commands[] = {\n'
             '    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_Real, '
             '.tag = SCPI_MAXP(0),},\n'
             '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n'
             '};\n')
    hdr4 = ("| SCPI Command | Description | Example | Firmware Callback |\n"
            "| -- | -- | -- | -- |\n")
    cases_def = (
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | SCPI_Real |\n", 0,
         "registered callback"),
        (hdr4 + "| SYST:DEV:NAME | x | - | SCPI_Real |\n", 0,
         "abbreviated command"),
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | SCPI_Real (see note) |\n", 0,
         "trailing prose"),
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | SCPI_Imaginary |\n", 1,
         "nonexistent callback"),
        (hdr4 + "| SYST:DEV:NAME | x | - | SCPI_Imaginary |\n", 1,
         "abbreviated command, wrong callback"),
        ("| Command | Description | Example | Callback |\n| -- | -- | -- | -- |\n"
         "| SYSTem:DEVice:NAME | x | - | SCPI_Imaginary |\n", 1,
         "short 'Callback' header, wrong callback"),
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | |\n", 1,
         "empty callback cell"),
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | SCPI_Real\\_Bogus |\n", 1,
         "markdown-escaped nonexistent callback (not cut at the backslash)"),
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | SCPI\\_Real |\n", 0,
         "markdown-escaped real callback"),
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | _SCPI_Real_ |\n", 0,
         "underscore-emphasised real callback"),
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | __SCPI_Real__ |\n", 0,
         "double-underscore-emphasised real callback"),
        (hdr4 + "| SYSTem:DEVice:NAME | x | - | _SCPI_Bogus_ |\n", 1,
         "underscore-emphasised nonexistent callback"),
        ("| SCPI Command | Description | Example | **Firmware Callback** |\n"
         "| -- | -- | -- | -- |\n"
         "| SYSTem:DEVice:NAME | x | - | SCPI_Imaginary |\n", 1,
         "bold callback header, wrong callback"),
        ("| SCPI Command | Description |\n| -- | -- |\n"
         "| SYSTem:DEVice:NAME | x |\n", 0, "no callback column"),
    )
    cases, failures = len(cases_def), 0
    for md, want_fail, label in cases_def:
        with tempfile.TemporaryDirectory() as d:
            c = os.path.join(d, "scpi.c")
            with open(c, "w", encoding="utf-8") as fh:
                fh.write(c_src)
            wiki = os.path.join(d, "wiki")
            os.makedirs(wiki)
            with open(os.path.join(wiki, "01.md"), "w", encoding="utf-8") as fh:
                fh.write(md)
            allow = os.path.join(d, "empty-allow.txt")
            with open(allow, "w", encoding="utf-8"):
                pass

            global self_test
            real_self_test = self_test
            argv_saved = sys.argv

            def _spy_pass():
                return 0

            try:
                self_test = _spy_pass
                sys.argv = ["scpi_wiki_sync.py", "--wiki", wiki, "--scpi", c,
                            "--allow", allow, "--arg-waivers", allow]
                with contextlib.redirect_stdout(io.StringIO()):
                    rc = main()
            finally:
                self_test = real_self_test
                sys.argv = argv_saved
        if (rc != 0) != bool(want_fail):
            failures += 1
            print(f"  FAIL callback check ({label}): main() --wiki returned "
                  f"{rc}, expected {'non-zero' if want_fail else 0}")

    # First-match dispatch. A spelling accepted by two registrations reaches
    # only the FIRST one in table order (findCommandHeader), so the wiki must
    # name that one. Driven directly: through main() the collision itself would
    # trip the #907 style gate and mask the callback check's verdict.
    collide = [("SYSTem:StartStreamData", "SCPI_StartStreaming"),
               ("SYSTem:StopStreamData", "SCPI_StopStreaming")]
    first_match_def = (
        ([("SYST:S", "SCPI_StopStreaming")], 1,
         "SYST:S names the SECOND match (unreachable)"),
        ([("SYST:S", "SCPI_StartStreaming")], 0,
         "SYST:S names the first match"),
        ([("SYSTem:StopStreamData", "SCPI_StopStreaming")], 0,
         "full spelling reaches its own registration"),
    )
    # A non-canonical entry must be REFUSED (registered_patterns exits), never
    # read as its first callback token. One case per construct the audits used,
    # plus a canonical control that must still parse.
    shapes = (
        ('.callback = SCPI_Old ? SCPI_New : SCPI_Old,', True,
         "compound initializer"),
        ('.callback = SCPI_Real, .callback = SCPI_New,', True,
         "repeated .callback (C runs the last)"),
        ('.callback = SCPI_Real, .extra = 1,', True, "extra field"),
        ('.callback = SCPI_Real,', False, "canonical entry (control)"),
        ('.callback = SCPI_Real, .tag = SCPI_TAG_STREAM_OK,', False,
         "canonical entry with a .tag (control, #1358)"),
        ('.callback = SCPI_Real, .tag = SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION',
         False, "two OR-ed tags, no trailing comma (control)"),
        ('.callback = SCPI_Real, .tag = SCPI_TAG_STREAM_OK, '
         '.callback = SCPI_New,', True, "repeated .callback after a .tag"),
        ('.tag = SCPI_TAG_STREAM_OK, .callback = SCPI_Real,', True,
         ".tag before .callback"),
        ('.callback = SCPI_Real, .tag = 5,', True,
         ".tag that is not an SCPI_TAG_ name"),
        ('.callback = SCPI_Real, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),',
         False, "a gate tag OR-ed with SCPI_MAXP (control, #1401)"),
        ('.callback = SCPI_Real, .tag = SCPI_MAXP(0),', False,
         "SCPI_MAXP alone (control, #1401)"),
        ('.callback = SCPI_Real, .tag = SCPI_MAXP(N),', True,
         "SCPI_MAXP with a non-literal argument"),
    )
    sentinel = '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n'
    whole = (
        ('const scpi_command_t scpi_commands[] = {\n'
         '    [0] = {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_Old},\n'
         '    [0].callback = SCPI_New,\n    [1] = {.pattern = NULL, '
         '.callback = SCPI_NotImplemented},\n};\n', True,
         "array designator overriding the callback outside the entry"),
        ('#define SCPI_Old SCPI_New\n'
         'const scpi_command_t scpi_commands[] = {\n'
         '    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_Old,},\n'
         + sentinel + '};\n', True, "#define aliasing a registered callback"),
        ('#define SCPI_UNRELATED_BUDGET 5\n'
         'const scpi_command_t scpi_commands[] = {\n'
         '    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_Old,},\n'
         + sentinel + '};\n', False, "an unrelated #define (control)"),
    )
    entry = '    {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_Old,},\n'
    ALIAS = "#define SCPI_Old SCPI_New\n"
    whole += (
        ('const scpi_command_t scpi_commands[] = {\n' + entry
         + '#include "override.h"\n' + sentinel + '};\n', True,
         "#include inside the table", {"sub/override.h": "[0].callback = SCPI_New,\n"}),
        ('#include "../aliases.h"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         "#define alias in a header outside the table's directory",
         {"aliases.h": "#define SCPI_Old SCPI_New\n"}),
        ('#include "../ok.h"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', False,
         "#include outside the table, no alias (control)",
         {"ok.h": "#define UNRELATED 1\n"}),
        # #1316: a quoted include of ANY suffix that resolves inside the tree
        # is scanned, transitively; an unreferenced file is not.
        ('#include "aliases.inc"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         ".inc alias beside the table (#1316)",
         {"sub/aliases.inc": ALIAS}),
        ('#include "../aliases.inc"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         ".inc alias reached by a relative path (#1316)",
         {"aliases.inc": ALIAS}),
        ('#include "aliases.inc"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         ".inc alias found only through an -I-style tree path (#1316)",
         {"cfg/aliases.inc": ALIAS}),
        ('#include "../hdr.h"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         ".def alias included from a header (#1316)",
         {"hdr.h": '#include "deep/x.def"\n', "deep/x.def": ALIAS}),
        ('#include "a.inc"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         "alias two non-.c/.h includes deep (#1316)",
         {"sub/a.inc": '#include "b.def"\n', "sub/b.def": ALIAS}),
        ('%:include "aliases.inc"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         ".inc alias included with the %: digraph (#1316)",
         {"sub/aliases.inc": ALIAS}),
        ('#include "Aliases.INC"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         "include spelled in another case, as Windows resolves it (#1316)",
         {"sub/aliases.inc": ALIAS}),
        ('#include /* platform */ "aliases.inc"\nconst scpi_command_t '
         'scpi_commands[] = {\n' + entry + sentinel + '};\n', True,
         "a comment between #include and its operand (#1316 r1)",
         {"sub/aliases.inc": ALIAS}),
        ('/* note\n */ #include "aliases.inc"\nconst scpi_command_t '
         'scpi_commands[] = {\n' + entry + sentinel + '};\n', True,
         "a multi-line comment ending before #include (#1316 r1)",
         {"sub/aliases.inc": ALIAS}),
        ('#include /* platform\n */ "aliases.inc"\nconst scpi_command_t '
         'scpi_commands[] = {\n' + entry + sentinel + '};\n', True,
         "a comment spanning lines inside #include (#1316 r1)",
         {"sub/aliases.inc": ALIAS}),
        ('#include "aliases.h"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', True,
         "an upper-case .H header, as Windows resolves it (#1316 r1)",
         {"sub/Aliases.H": ALIAS}),
        ('#include "ok.inc"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', False,
         ".inc include with no alias (control, #1316)",
         {"sub/ok.inc": "#define UNRELATED 1\n"}),
        ('const scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', False,
         "an alias in a .inc nothing includes (control, #1316)",
         {"stray.inc": ALIAS}),
        ('#include "loop.inc"\nconst scpi_command_t scpi_commands[] = {\n'
         + entry + sentinel + '};\n', False,
         "a .inc that includes itself terminates (control, #1316)",
         {"sub/loop.inc": '#include "loop.inc"\n#define UNRELATED 1\n'}),
        ('// note ' + "\\" * 2 + '\n\n#define SCPI_Old SCPI_New\n'
         'const scpi_command_t scpi_commands[] = {\n' + entry + sentinel
         + '};\n', True, "alias after a comment ending in two backslashes"),
        ('%:define SCPI_Old SCPI_New\n'
         'const scpi_command_t scpi_commands[] = {\n' + entry + sentinel
         + '};\n', True, "alias spelled with the %: digraph"),
        ('/* note */ %:define SCPI_Old SCPI_New\n'
         'const scpi_command_t scpi_commands[] = {\n' + entry + sentinel
         + '};\n', True, "digraph alias after a comment on its line"),
        ('#if 0\nconst scpi_command_t scpi_commands[] = {};\n#endif\n'
         'const scpi_command_t scpi_commands[2] = {\n'
         '    [0] = {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_Old},\n'
         '    [0].callback = SCPI_New,\n    [1] = {.pattern = NULL, '
         '.callback = SCPI_NotImplemented},\n};\n', True,
         "#if 0 decoy before a SIZED real table"),
        ('const char *s = "scpi_command_t scpi_commands[] = {}";\n'
         'const scpi_command_t scpi_commands[] = {\n'
         '    [0] = {.pattern = "SYSTem:DEVice:NAME", .callback = SCPI_Old},\n'
         '    [0].callback = SCPI_New,\n    [1] = {.pattern = NULL, '
         '.callback = SCPI_NotImplemented},\n};\n', True,
         "decoy table declaration inside a string literal"),
    )
    for src, want_refused, label, *extra in whole:
        with tempfile.TemporaryDirectory() as d:
            os.mkdir(os.path.join(d, ".git"))       # the source-tree root
            os.mkdir(os.path.join(d, "sub"))
            for rel, body in (extra[0] if extra else {}).items():
                os.makedirs(os.path.dirname(os.path.join(d, rel)), exist_ok=True)
                with open(os.path.join(d, rel), "w", encoding="utf-8") as fh:
                    fh.write(body)
            c = os.path.join(d, "sub", "scpi.c")
            with open(c, "w", encoding="utf-8") as fh:
                fh.write(src)
            cases += 1
            try:
                with contextlib.redirect_stdout(io.StringIO()):
                    registered_patterns(c)
                refused = False
            except SystemExit:
                refused = True
            if refused != want_refused:
                failures += 1
                print(f"  FAIL callback check ({label}): "
                      f"{'refused' if refused else 'parsed'}, expected "
                      f"{'refused' if want_refused else 'parsed'}")

    for tail, want_refused, label in shapes:
        with tempfile.TemporaryDirectory() as d:
            c = os.path.join(d, "scpi.c")
            with open(c, "w", encoding="utf-8") as fh:
                fh.write('const scpi_command_t scpi_commands[] = {\n'
                         '    {.pattern = "SYSTem:DEVice:NAME", ' + tail + '},\n'
                         '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n'
                         '};\n')
            cases += 1
            try:
                with contextlib.redirect_stdout(io.StringIO()):
                    registered_patterns(c)
                refused = False
            except SystemExit:
                refused = True
            if refused != want_refused:
                failures += 1
                print(f"  FAIL callback check ({label}): "
                      f"{'refused' if refused else 'parsed'}, expected "
                      f"{'refused' if want_refused else 'parsed'}")

    for wiki_cbs, want, label in first_match_def:
        cases += 1
        got = len(callback_violations(collide, wiki_cbs))
        if got != want:
            failures += 1
            print(f"  FAIL callback check ({label}): {got} violation(s), "
                  f"expected {want}")
    return cases, failures


def _self_test_arguments():
    """Pin the #1196 argument check, each case through `main() --wiki`.

    One synthetic command per case, documented and with the right callback, so
    the argument check alone decides the exit code. `want` is the exit code and
    `says` a phrase stdout must (or, starting with "!", must not) contain: an
    exit code alone cannot tell WHICH check failed.
    """
    import contextlib
    import io
    import tempfile

    cmd = "SYSTem:DEVice:NAME"
    real, none = "SCPI_Real, .tag = SCPI_MAXP(%d)", "SCPI_Real"
    over, miss = "example(s) send more", "in neither the example nor"
    plain = "not one plain use of the row's command"
    # `description` in a 1-tuple goes in the command cell, after the command.
    # (callback and tag, description, example, waivers, extra argv, want, says, why)
    table = [
        (real % 1, "x", cmd + " 1", "", [], 0, "!" + miss, "shown in the example"),
        (real % 0, "x", cmd, "", [], 0, "!" + miss, "takes none, shows none"),
        (real % 1, "x", cmd + " 1,2", "", [], 1, over, "too many in the example"),
        (real % 1, "x", cmd + " 1,2", "", ["--ghosts-warn-only"], 0, over,
         "too many, scheduled: the wiki is pushed first"),
        (real % 2, "`SYST:DEV:NAME <a>[,<b>]` sets it", cmd + " 1", "", [], 0,
         "!" + miss, "missing in the example, named in the text"),
        (real % 2, "`SYST:DEV:NAME <a\\|b>,<c>`", cmd + " 1", "", [], 0,
         "!" + miss, "an escaped pipe in a code span"),
        (real % 1, "`SYST:DEV:NAME \\<a\\>`", cmd, "", [], 1, miss,
         "other backslashes in a code span are shown, so not plain"),
        (real % 2, "x", cmd + " 1", "", [], 1,
         "shows 1; argument 2 of 2 is " + miss, "missing everywhere, and named"),
        (real % 3, "x", cmd, "", ["--ghosts-warn-only"], 1,
         "shows 0; arguments 1 to 3 of 3 are " + miss, "scheduled runs still fail on it"),
        (real % 1, "Optional 1 applies it", cmd, "", [], 1, miss,
         "prose about an argument is not a use of it"),
        (real % 1, "SYST:DEV:NAME 1 outside a code span", cmd, "", [], 1, miss,
         "only a code span counts in the text"),
        (real % 1, "`SYST:DEV:OTHer 1`", cmd, "", [], 1, miss,
         "another command's use"),
        (real % 1, "`SYST:DEV:NAME? 1`", cmd, "", [], 1, miss,
         "the query's use is not the setter's"),
        (real % 1, "`SYST:DEV:NAME 1,2` answers -108", cmd + " 1", "", [], 0,
         "!" + over, "the text may quote a refused use"),
        (real % 1, "`SYST:DEV:NAME 1,2` answers -108", cmd, "", [], 1, miss,
         "... and a refused use documents nothing"),
        (real % 1, "x", cmd + ' "a,1,B"', "", [], 0, "!" + over,
         "a comma inside quotes separates nothing"),
        (real % 1, "x", cmd + ' "a""b",1,2', "", [], 1, over,
         "a doubled quote does not end the string"),
        (real % 1, "x", cmd + " 'a''b',1", "", [], 1, over,
         "... nor does a doubled single quote"),
        (real % 2, "x", cmd + " 0,-.5", "", [], 0, "!" + miss,
         "a signed fraction is a number"),
        (real % 2, "x", cmd + " 0,-.5,1", "", [], 1, over,
         "... and does not stop the count"),
        (real % 1, "`SYST:DEV:NAME <a>`", ":" + cmd + " 1,2", "", [], 1, over,
         "a header with the root colon"),
        (real % 1, "x", cmd + ' "SYST:DEV:NAME 1,2"', "", [], 0, "!" + over,
         "a command inside a quoted argument is not a use"),
        (real % 1, "`SYST:OTH \"SYST:DEV:NAME 1\"`", cmd, "", [], 1, miss,
         "... nor inside another command's argument"),
        (real % 0, "x", cmd + " on", "", [], 1, over, "a lower-case word"),
        (real % 3, "x", cmd + "  #H48, #q17,  #B01", "", [], 0, "!" + miss,
         "#H, #Q and #B numbers, and spaces after a comma"),
        (real % 1, "x", cmd + "<br>`" + cmd + " ON`", "", [], 0, "!" + miss,
         "the second of two examples, in backticks"),
        (real % 2, (" \\<a\\>[,\\<b\\>]",), "-", "", [], 0, "!" + miss,
         "arguments in the command cell"),
        (real % 2, (" <br> \\<a\\>",), "-", "", [], 1,
         "shows 1; argument 2 of 2 is " + miss, "... counted, not assumed"),
        (real % 1, (" (see \\<a\\>)",), "-", "", [], 1, miss,
         "... and only as one plain use"),
        (real % 1, "x", "-", "", [], 1, miss,
         "`-` does not hide an argument"),
        (real % 1, "x", "", "", [], 1, miss, "... nor does an empty cell"),
        (real % 1, "`SYST:DEV:NAME <a>`", "-", "", [], 0, "!" + miss,
         "... but the text may show it"),
        (real % 0, "x", "-", "", [], 0, "!" + plain, "no example, no argument"),
        (real % 1, "x", cmd + " 0x48", "", [], 1,
         "SYSTem:DEVice:NAME: " + cmd + " 0x48\n\n  Write exactly one command "
         'per line, for example:\n    SYST:COMM:I2C:TRAN? 72,"00",2',
         "0x is not a number; the line and a good one are shown"),
        (real % 1, "`SYST:DEV:NAME 0x48`", cmd, "", [], 1, miss,
         "... and documents nothing in the text"),
        ("SCPI_NotImplemented", "x", cmd + " 0xFF,0x00", "", [], 0,
         "!" + plain, "a placeholder's example is not checked"),
    ] + [
        # Each of these fails as an example, whatever the maximum allows, and
        # documents nothing in the text.
        row for use, why in (
            ("1,@b", "an unknown character"),
            ("#15a,b,c", "block data"),
            ("1 E0, 0", "a space inside a number"),
            ("10 ms,2", "a unit"),
            ("10ms", "a unit with no space"),
            ("(@1,2)", "an expression"),
            ("1,", "nothing after a comma"),
            ("1 2", "no comma"),
            ("1 ,2", "a space before a comma"),
            ('"a', "an open quote"),
            ("<a,b>", "a comma inside a placeholder"),
            ("1;NAME 1,2", "a relative command after a semicolon"),
            ("1;:SYST:DEV:NAME 1", "a second command"),
            ("\u2192 1,2", "a reply after the command"),
            ("1 sets it, then wait", "prose after the arguments"),
            ("turns it on", "prose for arguments"),
            ("1,\u00a02", "a no-break space"),
            ("\u0661", "a digit that is not ASCII"))
        for row in (
            (real % 3, "`SYST:DEV:NAME <a>,<b>,<c>`", cmd + " " + use, "", [],
             1, plain, "not plain: " + why),
            (real % 1, "`SYST:DEV:NAME " + use + "`", cmd, "", [], 1, miss,
             "in the text, documents nothing: " + why))
    ] + [
        (real % 1, "`SYST:DEV:NAME <a>`", cmd + '"a"', "", [], 1, plain,
         "not plain: no space after the header"),
        (real % 1, "`SYST:DEV:NAME <a>`", "Set it: " + cmd + " 1", "", [], 1,
         plain, "not plain: prose before the command"),
        (real % 1, "`SYST:DEV:NAME <a>`", "SYST:OTHer 1", "", [], 1, plain,
         "another command is not an example of this one"),
        (real % 1, (" <a>",), "-", "", [], 1, cmd + ": <a> is read as HTML",
         "a placeholder the page hides, in the command cell"),
        (real % 1, "x", cmd + " <a>", "", [], 1, cmd + ": <a> is read as HTML",
         "... in the example"),
        (real % 0, "the <name> to set", cmd, "", [], 1,
         cmd + ": <name> is read as HTML", "... anywhere in a command row"),
        (real % 0, "a <b\\>", cmd, "", [], 1, "is read as HTML",
         "... half escaped"),
        (real % 0, "<ul><li>1 < 2</li></ul> \\<a\\> &lt;b&gt; `<c>`<br>", cmd,
         "", [], 0, "!readers cannot see", "what the page does show"),
        (real % 1, "x", cmd + " \\<a\\>", "", [], 0, "!" + miss,
         "an escaped placeholder in the example"),
        (real % 1, "x", "`" + cmd + " <a>`", "", [], 0, "!" + miss,
         "... or one in backticks"),
        (real % 1, "x", cmd + " &lt;a&gt;", "", [], 0, "!" + miss,
         "... or written with entities"),
        (real % 1, "`SYST:DEV:NAME <a>`", cmd + " 1&lt;br&gt;" + cmd + " 2", "",
         [], 1, plain, "an escaped <br> is text, not a line break"),
        (real % 1, "x", "`" + cmd + ' "a<br>b"`', "", [], 0, "!" + plain,
         "... and so is one in a code span"),
        (real % 1, "`SYST:DEV:NAME <a>`", cmd + " 1 `", "", [], 1, plain,
         "a stray backtick is text"),
        (real % 1, "SYST:DEV:NAME 1", cmd, "", [], 1, miss,
         "a use in the text that is not in backticks"),
        (real % 1, "`SYST:DEV:NAME <a>`", "`" + cmd + " 1\\|2`", "", [], 1,
         cmd + " 1|2", "a refused line is shown as on the page"),
        (real % 1, "x", "``" + cmd + " 1``", "", [], 0, "!" + miss,
         "two backticks close at two"),
        (real % 1, "``SYST:DEV:NAME 1`", cmd, "", [], 1, miss,
         "... and not at one"),
        (real % 1, "\\`SYST:DEV:NAME 1`", cmd, "", [], 1, miss,
         "an escaped backtick opens nothing"),
        (real % 2, "<!-- `SYST:DEV:NAME <a>,<b>` -->", cmd + " 1", "", [], 1,
         "01.md:3: an HTML comment", "a commented-out use"),
        (real % 1, "x <!-- note -->", cmd + " 1", "", ["--ghosts-warn-only"],
         1, "01.md:3: an HTML comment", "... any comment, scheduled too"),
        (real % 2, "x", cmd + " 1 | SCPI_Real | `SYST:DEV:NAME <a>,<b>`", "",
         [], 1, cmd + ": 6 cells in a table of 4 columns",
         "a cell past the last column"),
        (real % 1, "0 | 1", cmd + " 1", "", [], 1,
         cmd + ": 5 cells in a table of 4 columns", "an unescaped pipe"),
        (real % 1, "0 \\| 1", cmd + " 1", "", [], 0, "!readers cannot see",
         "an escaped pipe is one cell"),
        (real % 1, "`SYST:DEV:NAME <a>`", cmd + " @", "", ["--ghosts-warn-only"],
         1, plain, "not plain, scheduled: still fails"),
        (none, "x", cmd + " 1", "", [], 1, "declare no SCPI_MAXP",
         "no declared maximum is reported, not skipped"),
        ("SCPI_NotImplemented", "x", cmd, "", [], 0,
         "1 placeholder(s) (SCPI_NotImplemented), arguments not checked\n    "
         + cmd, "a placeholder is listed by name"),
        (real % 2, "x", cmd + " 1", cmd + " 1/2  # read to refuse it", [], 0,
         "!" + miss, "waived"),
        (real % 3, "x", cmd + " 1", cmd + " 1/2  # read to refuse it", [], 1,
         miss, "a waiver does not cover a new argument"),
        (real % 1, "x", cmd + " 1", cmd + " 0/1  # read to refuse it", [], 1,
         "no longer match", "a stale waiver"),
        (real % 1, "x", cmd + " 1", cmd + " 0/1  # read to refuse it",
         ["--ghosts-warn-only"], 0, "no longer match",
         "a stale waiver, scheduled"),
        (real % 2, "x", cmd + " 1", cmd + " 1/2", [], "expected one", "",
         "a waiver without a reason is refused"),
    ]
    heads = [("*ESE 1", ("*ESE", 1)), ("*IDN?", ("*IDN?", 0)), (":*ESE 1", None),
             (":SYST:ECHO 1", ("SYST:ECHO", 1)), ("::SYST:ECHO 1", None),
             ("SYST:*ESE 1", None)]
    cases, failures = len(table) + len(heads), 0
    for line, want in heads:
        if plain_use(line) != want:
            failures += 1
            print(f"  FAIL plain_use({line!r}) = {plain_use(line)!r}, "
                  f"expected {want!r}")
    global self_test
    for cb, text, example, waivers, extra, want, says, why in table:
        with tempfile.TemporaryDirectory() as d:
            paths = {}
            for name, body in (
                    ("scpi.c", "const scpi_command_t scpi_commands[] = {\n"
                     '    {.pattern = "' + cmd + '", .callback = ' + cb + ",},\n"
                     "    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n"
                     "};\n"),
                    ("allow", ""), ("waivers", waivers + "\n"),
                    ("01.md", "| SCPI Command | Description | Example | "
                     "Callback |\n| -- | -- | -- | -- |\n| " + cmd
                     + (" | " + text if isinstance(text, str)
                        else text[0] + " | x")
                     + " | " + example + " | " + cb.split(",")[0] + " |\n")):
                paths[name] = os.path.join(d, name)
                with open(paths[name], "w", encoding="utf-8") as fh:
                    fh.write(body)
            real_self_test, argv_saved, out = self_test, sys.argv, io.StringIO()
            try:
                self_test = lambda: 0      # main() runs it; do not recurse
                sys.argv = ["x", "--wiki", d, "--scpi", paths["scpi.c"],
                            "--allow", paths["allow"],
                            "--arg-waivers", paths["waivers"]] + extra
                with contextlib.redirect_stdout(out):
                    rc = main()
            except SystemExit as e:
                rc = want if isinstance(want, str) and want in str(e) else e
            finally:
                self_test, sys.argv = real_self_test, argv_saved
        text_ok = (says[1:] not in out.getvalue() if says.startswith("!")
                   else says in out.getvalue())
        if rc != want or not text_ok:
            failures += 1
            print(f"  FAIL argument check ({why}): exit {rc}, expected {want}"
                  + ("" if text_ok else f"; stdout vs {says!r}"))
    return cases, failures


def self_test():
    """Check the abbreviation rule and the #907 house-style gate.

    Kept in the tool rather than a side file so it cannot drift away from the
    functions it covers, and so CI runs it for free.
    """
    failures = 0
    for written, pattern, expected, why in SELF_TEST_CASES:
        got = is_form_of(written, pattern)
        if got != expected:
            failures += 1
            print(f"  FAIL is_form_of({written!r}, {pattern!r}) = {got}, "
                  f"expected {expected} -- {why}")
    e2e_cases, e2e_failures = _self_test_end_to_end()
    failures += e2e_failures
    style_cases, style_failures = _self_test_style()
    failures += style_failures
    dup_cases, dup_failures = _self_test_duplicate_patterns()
    failures += dup_failures
    domain_cases, domain_failures = _self_test_domain_guard()
    failures += domain_failures
    entry_cases, entry_failures = _self_test_style_only_entry()
    failures += entry_failures
    wiki_cases, wiki_failures = _self_test_wiki_entry()
    failures += wiki_failures
    cb_cases, cb_failures = _self_test_callbacks()
    failures += cb_failures
    stdout_cases, stdout_failures = _self_test_diagnostics_stdout()
    failures += stdout_failures
    stream_cases, stream_failures = _self_test_stream_table()
    failures += stream_failures
    arg_cases, arg_failures = _self_test_arguments()
    failures += arg_failures
    if failures:
        print(f"\n::error::{failures} self-test(s) failed")
        return 1
    print(f"self-test: {len(SELF_TEST_CASES)}/{len(SELF_TEST_CASES)} matcher "
          f"cases + {e2e_cases}/{e2e_cases} end-to-end cases + "
          f"{style_cases}/{style_cases} house-style cases + "
          f"{dup_cases}/{dup_cases} duplicate-pattern cases + "
          f"{domain_cases}/{domain_cases} domain-guard cases + "
          f"{entry_cases}/{entry_cases} style-only entry cases + "
          f"{wiki_cases}/{wiki_cases} wiki-entry cases + "
          f"{cb_cases}/{cb_cases} callback-name cases + "
          f"{stdout_cases}/{stdout_cases} diagnostics-stdout cases + "
          f"{stream_cases}/{stream_cases} stream-table cases + "
          f"{arg_cases}/{arg_cases} argument cases pass")
    return 0


def _self_test_end_to_end():
    """Pin the false-pass holes an adversarial audit found and proved.

    All fail toward SILENCE -- the checker exited 0 while a shipped command
    had no wiki row, or a live line was treated as dead -- which is the one
    failure direction that makes a gate worse than useless, so each is
    pinned here rather than trusted to stay fixed.
    """
    import tempfile
    cases, failures = 11, 0
    src = ('const scpi_command_t scpi_commands[] = {\n'
           '    {.pattern = "SYSTem:WIFI:" "DEBUG?", .callback = SCPI_A,},\n'
           '    {.pattern = "SYSTem:POWer:OTG", .callback = SCPI_B,},\n'
           '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n')
    with tempfile.TemporaryDirectory() as d:
        c = os.path.join(d, "scpi.c")
        with open(c, "w", encoding="utf-8") as fh:
            fh.write(src)

        # (1) Adjacent string literals concatenate in C. Missing this dropped
        # the command from `live`, where it could never be reported at all.
        live, _, _live_list = registered_patterns(c)
        if "SYSTem:WIFI:DEBUG?" not in live:
            print("  FAIL end-to-end: a concatenated .pattern was not extracted"
                  " -- it would be invisible to the whole check")
            failures += 1

        # (2) A bare mention in prose must NOT stand in for a table row. The
        # audit mutation-proved the old behaviour: deleting one prose sentence
        # flipped the verdict, so the sentence was carrying it.
        wiki = os.path.join(d, "wiki")
        os.makedirs(wiki)
        with open(os.path.join(wiki, "01.md"), "w", encoding="utf-8") as fh:
            fh.write("| SCPI Command | Description | Example | Callback |\n"
                     "| -- | -- | -- | -- |\n"
                     "| SYSTem:WIFI:DEBUG? | x | x | SCPI_A |\n\n"
                     "Prose only: SYSTem:POWer:OTG is diagnostic.\n")
        rows = wiki_rows(wiki)
        written = [cmd for cmd, _ in rows]
        if any(is_form_of(w, "SYSTem:POWer:OTG") for w in written):
            print("  FAIL end-to-end: a command mentioned only in prose counted"
                  " as documented -- the gate can be satisfied without writing"
                  " a row")
            failures += 1

        # (3) A cell in an UNRELATED table must not vouch for a missing command
        # row -- including when it spells the command EXACTLY. An audit
        # reproduced both forms on the real wiki: deleting the DIO:COUNter? row
        # left the checker green while another table happened to contain the
        # abbreviation DIO:COUN? (fixed in #805), and again while another table
        # contained the exact text DIO:COUNter? (#807, fixed here). Both cells
        # below are present at once, so this fails if either path returns.
        wiki2 = os.path.join(d, "wiki2")
        os.makedirs(wiki2)
        with open(os.path.join(wiki2, "01.md"), "w", encoding="utf-8") as fh:
            fh.write("| SCPI Command | Description |\n| -- | -- |\n"
                     "| SYSTem:REboot | x |\n\n"
                     "| Signal | Example |\n| -- | -- |\n"
                     "| counter note | DIO:COUN? |\n"
                     "| exact note | DIO:COUNter? |\n")
        rows2 = wiki_rows(wiki2)
        written2 = [cmd for cmd, _ in rows2]
        if any(is_form_of(w, "DIO:COUNter?") for w in written2):
            print("  FAIL end-to-end: a cell in an unrelated table vouched for "
                  "a command with no row of its own")
            failures += 1

        # (4) A `//` comment ending in a backslash-newline splices onto the
        # next physical line (C phase 2, before phase 3 even recognises the
        # comment), so it can swallow a WHOLE registration line that then
        # never compiles in -- but `strip_c_comments` must still treat it as
        # dead, not live, or a deleted command is reported as if it shipped
        # (#976 audit round 6). Checking `in commented` as well as
        # `not in live2` (not just the latter alone) keeps this case
        # non-vacuous on its own: a stripper that broke extraction entirely,
        # rather than correctly classifying the splice, would also satisfy
        # a bare `not in live2`.
        spliced_src = (
            'const scpi_command_t scpi_commands[] = {\n'
            '    // disabled for now \\\n'
            '    {.pattern = "SYSTem:SPLICE:TEST", .callback = SCPI_C,},\n'
            '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n')
        c2 = os.path.join(d, "spliced.c")
        with open(c2, "w", encoding="utf-8") as fh:
            fh.write(spliced_src)
        live2, commented2, _live_list2 = registered_patterns(c2)
        if "SYSTem:SPLICE:TEST" in live2 or "SYSTem:SPLICE:TEST" not in commented2:
            print("  FAIL end-to-end: a registration line spliced into a "
                  "`//` comment by a trailing backslash was not correctly "
                  "classified as dead -- the compiler never builds it")
            failures += 1

        # (5) #1066: a splice that CREATES (or ENDS) a comment marker. `/` +
        # backslash-newline + `/` is `//` to the compiler, so the
        # registration after it is dead; likewise a splice-made `/*`. A
        # splice-made `*/` closes a block comment early, so the registration
        # after it is LIVE, which a raw reader hid. A live neighbour keeps
        # each case non-vacuous.
        bs = "\\"
        for label, body, dead in (
                ("`//`", "    /" + bs + "\n/ {.pattern = \"SYSTem:SPLICE:OPEN\","
                 " .callback = SCPI_C,},\n", True),
                ("`/*`", "    /" + bs + "\n* {.pattern = \"SYSTem:SPLICE:OPEN\","
                 " .callback = SCPI_C,}, */\n", True),
                ("`*/`", "    /* x *" + bs + "\n/ {.pattern = \"SYSTem:SPLICE:OPEN\","
                 " .callback = SCPI_C,},\n    /* y */\n", False)):
            src3 = ("const scpi_command_t scpi_commands[] = {\n" + body +
                    "    {.pattern = \"SYSTem:LIVE:ONE\", .callback = SCPI_C,},\n"
                    "    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n")
            c3 = os.path.join(d, "spliced_open.c")
            with open(c3, "w", encoding="utf-8") as fh:
                fh.write(src3)
            live3, commented3, _ll3 = registered_patterns(c3)
            if dead:
                ok = ("SYSTem:SPLICE:OPEN" not in live3
                      and "SYSTem:SPLICE:OPEN" in commented3
                      and "SYSTem:LIVE:ONE" in live3)
            else:
                ok = ("SYSTem:SPLICE:OPEN" in live3
                      and "SYSTem:LIVE:ONE" in live3)
            if not ok:
                print("  FAIL end-to-end: a splice-made " + label + " marker "
                      "was misread -- the compiler reads the joined text")
                failures += 1

        # (6)/(7) Phase 2 must run ONCE. `// note ` + two backslashes +
        # newline + a blank line: the splice consumes the second backslash and
        # the newline, the first survives as plain text, and the comment ends
        # at the blank line -- so the registration after it is LIVE. A
        # scanner that re-applies the continuation swallowed it.
        for label, pats in (("registration", ("SYSTem:HIDDEN",)),
                            ("duplicate", ("SYSTem:HIDDEN", "SYSTem:HIDDEN"))):
            body = "".join('    {.pattern = "' + q + '", .callback = SCPI_C,},\n'
                           for q in pats)
            src4 = ("const scpi_command_t scpi_commands[] = {\n"
                    "    // note " + bs + bs + "\n\n" + body +
                    "    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n")
            c4 = os.path.join(d, "double_splice.c")
            with open(c4, "w", encoding="utf-8") as fh:
                fh.write(src4)
            live4, _c4, ll4 = registered_patterns(c4)
            if label == "registration":
                ok = "SYSTem:HIDDEN" in live4
            else:
                ok = (ll4.count("SYSTem:HIDDEN") == 2
                      and bool(duplicate_pattern_violations(ll4)))
            if not ok:
                print("  FAIL end-to-end: a hidden " + label + " after a "
                      "double-backslash line comment + blank line was "
                      "swallowed -- phase 2 ran twice")
                failures += 1

        # (8)/(9) An unterminated literal inside `#if 0` ends at its newline
        # (as the compiler reads it), it does not run on to the next quote.
        # `#define UNUSED "x` + two backslashes ends the line, then a lone
        # quote line: a scanner that lets the literal swallow newlines pairs
        # the quotes across the `#endif` and reads the commented GHOST
        # registration as live.
        for q in ('"', "'"):
            src5 = ("const scpi_command_t scpi_commands[] = {\n"
                    "#if 0\n"
                    "#define UNUSED " + q + "x" + bs + bs + "\n" + q + "\n"
                    "#endif\n"
                    "    // {.pattern = \"SYSTem:GHOST\", .callback = SCPI_A,},\n"
                    "    {.pattern = \"SYSTem:LIVE\", .callback = SCPI_A,},\n"
                    "    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n"
                    "#define LATER " + q + "y" + q + "\n")
            c5 = os.path.join(d, "open_literal.c")
            with open(c5, "w", encoding="utf-8") as fh:
                fh.write(src5)
            live5, commented5, _l5 = registered_patterns(c5)
            if not ("SYSTem:GHOST" in commented5 and "SYSTem:GHOST" not in live5
                    and "SYSTem:LIVE" in live5):
                print("  FAIL end-to-end: an unterminated " + q + " literal "
                      "in `#if 0` ran past its newline and flipped a "
                      "commented registration to live")
                failures += 1
    return cases, failures


def load_and_check_style(scpi_c):
    """(live, commented, style_short, style_ambig, style_dup, style_domain)
    for --scpi's table.

    `style_short`/`style_ambig` already have `STYLE_ALLOWLIST` applied.
    `style_dup` and `style_domain` do NOT -- see `duplicate_pattern_violations`
    and `domain_violations` for why neither an exact-duplicate pattern string
    nor a pattern outside the checker's modelled syntax has an allowlistable
    case. Shared by `--style-only` and the normal wiki-comparison flow so the
    two do not diverge on how the table is loaded or the allowlist is
    applied.
    """
    live, commented, live_list = registered_patterns(scpi_c)
    if not live:
        sys.exit(f"error: no .pattern entries found in {scpi_c!r} -- "
                 f"has the command table moved?")
    style_short, style_ambig = style_violations(live)
    style_short, style_ambig = apply_style_allowlist(
        style_short, style_ambig, STYLE_ALLOWLIST)
    style_dup = duplicate_pattern_violations(live_list)
    style_domain = domain_violations(live)
    return live, commented, style_short, style_ambig, style_dup, style_domain


def print_style_violations(short_v, ambig, dup, domain):
    """Print #907 house-style findings (S1, S2, S3, domain guard); return
    True if any remain."""
    if short_v:
        print(f"\n::error::{len(short_v)} SCPI node(s) have a short form "
              f"under 2 characters:")
        for pat, node in short_v:
            print(f"    {pat}  (node {node!r})")
        print("\n  A node starting lowercase has an EMPTY short form. That")
        print("  does NOT mean only the full spelling is ever legal -- it")
        print("  means the node ALSO matches the EMPTY string, so a")
        print("  degenerate header (e.g. a trailing colon with nothing")
        print("  after it) silently reaches this node too. Respell the")
        print("  node so its caps-prefix run is at least 2 characters (an")
        print("  all-caps node, one legal spelling, is always fine). See")
        print("  CLAUDE.md's SCPI Abbreviation Rule house-style note.")
    if ambig:
        print(f"\n::error::{len(ambig)} pair(s) of registered patterns "
              f"accept the SAME spelling:")
        for pair, spellings in ambig:
            print(f"    {' <-> '.join(pair)}  via {', '.join(spellings)}")
        print("\n  findCommandHeader takes the FIRST table match, so every")
        print("  pattern but the winner is silently unreachable by that")
        print("  spelling -- no error, just the wrong command. Respell one")
        print("  side so their short forms diverge.")
    if dup:
        print(f"\n::error::{len(dup)} pattern string(s) are registered more "
              f"than once:")
        for pat in dup:
            print(f"    {pat}")
        print("\n  findCommandHeader takes the FIRST table match, so every")
        print("  registration after the first with this EXACT pattern string")
        print("  is silently unreachable no matter what its callback does --")
        print("  no error, just dead code. Give it a distinct pattern string,")
        print("  or remove the duplicate registration.")
    if domain:
        print(f"\n::error::{len(domain)} pattern(s) use SCPI syntax this "
              f"checker cannot model:")
        for pat, construct in domain:
            print(f"    {pat}  ({construct})")
        print("\n  S1/S2/S3 above split a pattern on ':' only and treat")
        print("  every other character as an ordinary letter -- they do not")
        print("  know libscpi's own special syntax: matchPattern")
        print("  (utils.c:478) strips a trailing '#' repeat-count suffix")
        print("  and also accepts the spelling with it omitted, and")
        print("  matchCommand expands a '[...]' optional node into multiple")
        print("  accepted spellings. A pattern using either construct could")
        print("  collide with another registration at the PARSER while")
        print("  every check above reports clean, because they would treat")
        print("  '#'/'['/']' as ordinary characters instead. Respell the")
        print("  pattern within the modelled domain (letters and digits,")
        print("  ':' separators, a trailing '?', a leading '*'), or extend")
        print("  this checker to understand the construct before")
        print("  registering it.")
    return bool(short_v or ambig or dup or domain)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--scpi", default="firmware/src/services/SCPI/SCPIInterface.c")
    ap.add_argument("--self-test", action="store_true",
                    help="check the abbreviation matcher and exit")
    ap.add_argument("--style-only", action="store_true",
                    help="check the #907 house-style gate (S1/S2/S3 + domain "
                         "guard) over --scpi and exit -- no --wiki clone "
                         "needed")
    ap.add_argument("--wiki",
                    help="path to a clone of the daqifi-nyquist-firmware.wiki repo")
    ap.add_argument("--allow", default="tools/lint/scpi-wiki-allow.txt",
                    help="commands intentionally left out of the wiki")
    ap.add_argument("--arg-waivers", default="tools/lint/scpi-wiki-args.txt",
                    help="arguments a callback reads that the wiki does not "
                         "show, each with a reason")
    ap.add_argument("--ghosts-warn-only", action="store_true",
                    help="report ghost rows without failing (for scheduled "
                         "runs -- see the note in main())")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    if args.style_only:
        if self_test() != 0:  # a broken matcher/detector makes this verdict junk --
            return 1           # same guard the --wiki path takes below, not skipped here
        live, commented, style_short, style_ambig, style_dup, style_domain = \
            load_and_check_style(args.scpi)
        print(f"registered SCPI commands : {len(live)}")
        print(f"commented-out patterns   : {len(commented)} (not shipped, ignored)")
        print(f"house-style allowlist    : {len(STYLE_ALLOWLIST)} pattern(s)")
        has_violations = print_style_violations(
            style_short, style_ambig, style_dup, style_domain)
        if not has_violations:
            print("\nOK: no house-style violations (#907).")
            return 0
        return 1

    if not args.wiki:
        ap.error("--wiki is required (or use --self-test / --style-only)")

    if self_test() != 0:      # a broken matcher makes every verdict below junk
        return 1

    # #907 house style. Checked over the WHOLE live table on every run (see
    # the module docstring's HOUSE STYLE section for why there is no
    # diff-aware mechanism), and FATAL unconditionally -- unlike `ghosts`
    # below, there is no scheduled-run ordering trap to excuse it.
    live, commented, style_short, style_ambig, style_dup, style_domain = \
        load_and_check_style(args.scpi)
    rows = wiki_rows(args.wiki)
    allow = load_allowlist(args.allow)
    style_violated = print_style_violations(
        style_short, style_ambig, style_dup, style_domain)

    written = [cmd for cmd, _ in rows]
    # Documented means a COMMAND-TABLE ROW names it. Nothing else counts.
    #
    # Two looser rules were tried, and each was mutation-proved to be carrying
    # the verdict itself. "Appears anywhere on the page" let a single prose
    # sentence vouch for a missing row -- deleting the sentence flipped the
    # checker red. "Appears in any table cell" let a coincidental cell in an
    # unrelated table do the same (#807): narrower, but still a false pass, and
    # still invisible to whoever deleted the row.
    #
    # A command that genuinely has no row of its own belongs in the allowlist,
    # where the entry must state why -- which turns an implicit rule into a
    # decision someone wrote down.
    undocumented = sorted(
        p for p in live
        if p not in allow
        and not any(is_form_of(w, p) for w in written))

    # "Documented" means a command TABLE ROW names it. Searching the whole page
    # instead let a command pass on a passing mention inside another command's
    # prose -- which is how CONFigure:ADC:OBDiag looked documented while having
    # no row of its own.
    ghosts = sorted(
        {cmd for cmd, row in rows
         if not any(is_form_of(cmd, p) for p in live)
         and NOT_IMPLEMENTED_MARK not in row.lower()})

    # #1196: the wiki's Firmware Callback column is a claim about the code.
    cb_violations = callback_violations(
        registered_callbacks(args.scpi), wiki_callbacks(args.wiki))

    # #1196: so are the arguments its rows show.
    arg_drift = argument_drift(registered_maxima(args.scpi), args.wiki,
                               load_argument_waivers(args.arg_waivers), allow)

    print(f"registered SCPI commands : {len(live)}")
    print(f"commented-out patterns   : {len(commented)} (not shipped, ignored)")
    print(f"wiki command rows        : {len(rows)}")
    print(f"house-style allowlist    : {len(STYLE_ALLOWLIST)} pattern(s)")

    # #1353: the "Allowed while streaming" table against the table's tags.
    s_missing, s_wrong, s_ghosts = stream_table_drift(
        registered_stream_tags(args.scpi), wiki_stream_rows(args.wiki))
    print(f"allowed while streaming  : {len(registered_stream_tags(args.scpi))} "
          f"tagged, {len(wiki_stream_rows(args.wiki))} wiki row(s)")
    stream_fatal = bool(s_missing or s_wrong
                        or (s_ghosts and not args.ghosts_warn_only))
    if s_missing or s_wrong:
        print(f"\n::error::the wiki's 'Allowed while streaming' table "
              f"disagrees with the command table's tags (#1353):")
        for pat in s_missing:
            print(f"    {pat}: allowed mid-stream, no row in the table")
        for pat, fw, wk in s_wrong:
            print(f"    {pat}: tagged {fw}, the wiki says {wk or '(blank)'}")
    if s_ghosts:
        # Same ordering trap as `ghosts` below: the wiki is pushed before the
        # PR that tags a command merges.
        level = "warning" if args.ghosts_warn_only else "error"
        print(f"\n::{level}::{len(s_ghosts)} command(s) the wiki lists as "
              f"allowed while streaming are REFUSED mid-stream (-221):")
        for cmd in s_ghosts:
            print(f"    {cmd}")

    args_fatal = print_argument_drift(arg_drift, args.arg_waivers,
                                      args.ghosts_warn_only)
    args_clean = not (arg_drift[0] or arg_drift[1] or arg_drift[2]
                      or arg_drift[4] or arg_drift[5])  # [3] is information

    unseen = unseen_text(args.wiki)
    if unseen:
        print(f"\n::error::{len(unseen)} place(s) in the wiki hold text that "
              f"readers cannot see, so it must not count as documentation:")
        for where in unseen:
            print(f"    {where}")

    fatal_ghosts = ghosts and not args.ghosts_warn_only
    if (not undocumented and not ghosts and not style_violated and not unseen
            and not cb_violations and args_clean
            and not s_missing and not s_wrong and not s_ghosts):
        print("\nOK: the wiki and the command table agree (callback names and "
              "argument counts included), and the #907 house-style gate is "
              "clean.")
        return 0

    if undocumented:
        print(f"\n::error::{len(undocumented)} shipped SCPI command(s) are "
              f"missing from the wiki:")
        for cmd in undocumented:
            print(f"    {cmd}")
        print("\n  Add a row to the matching table in 01-SCPI-Interface.md")
        print("  (clone: https://github.com/daqifi/daqifi-nyquist-firmware.wiki.git).")
        print(f"  If a command is deliberately unpublished, add it to {args.allow}")
        print("  with a comment saying why.")

    if ghosts:
        # Warn-only exists for the SCHEDULED run against main, and the reason is
        # a real ordering trap: this gate fails a PR whose new command has no
        # wiki row, so the wiki must be pushed BEFORE that PR merges -- during
        # which main legitimately has a wiki entry for a command it does not yet
        # register. Failing the weekly run for that would punish following the
        # process. On a PR the checkout contains the new command, so a genuine
        # ghost still fails there.
        level = "warning" if args.ghosts_warn_only else "error"
        print(f"\n::{level}::{len(ghosts)} wiki command(s) are NOT registered "
              f"in the firmware -- calling them returns -113:")
        for cmd in ghosts:
            print(f"    {cmd}")
        print("\n  Either remove the row, or say 'NOT IMPLEMENTED' in it along")
        print("  with the reason. If the command was RENAMED, update the row to")
        print("  the new name instead of leaving the old one behind.")

    if cb_violations:
        print(f"\n::error::{len(cb_violations)} wiki row(s) name a Firmware "
              f"Callback that is not the registered one (#1196):")
        for cmd, cell, regs in cb_violations:
            print(f"    {cmd}: wiki says {cell or '(empty)'!r}, "
                  f"registered {', '.join(regs)}")
        print("\n  Correct the row's Firmware Callback cell to the registered "
              "function name.")

    return 1 if (undocumented or fatal_ghosts or style_violated
                 or cb_violations or stream_fatal or args_fatal or unseen) else 0


if __name__ == "__main__":
    sys.exit(main())
