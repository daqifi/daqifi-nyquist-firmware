#!/usr/bin/env python3
"""Every config-change claim in the SCPI sources is taken, held and released in order.

## Scope (#896)

Properties 1-5 below were written for the seven SYSTem:MEMory:* setters and
read only SCPIInterface.c and streaming.c. #896 measured what that left out: 15
Streaming_BeginConfigChange() calls in SCPIADC.c and 2 in SCPIDIO.c, on
commands such as CONF:ADC:RANGe and CONF:VOLTage:PRECision, ran under a gate
that triggered on their files and asserted nothing about them. Property 6 (the
#896 section, near the end of this file) covers every claim-taking function in
services/SCPI by SHAPE, fails closed on any shape it does not recognise, and
pins the set of claim-holding commands to tools/lint/scpi_claim_path-claimed.txt.

## Properties 1-5: the SYSTem:MEMory:* setters and the primitive

## What this protects

The seven `SYSTem:MEMory:*` setters (`SD:BUFfer`, `WIFI:BUFfer`, `USB:BUFfer`,
`SAMPle:POOL`, `ENCoder:BUFfer`, `AUTO`, `RESet`) must not mutate the memory
config while a streaming session is starting or running. #857 gave them that
protection through a SINGLE shared helper, `SCPI_MemRunClaimed`, which takes
`Streaming_BeginConfigChange()` before dispatching to each command's own
`...Claimed` body.

Four edits would silently remove the protection, and none is loud:

1. **Route one command off the helper** -- give it back a plain body that does
   its own stream-state test, or none. The other six keep working, so nothing
   on the bench necessarily notices.
2. **Gut the helper** -- remove the `Streaming_BeginConfigChange()` call
   inside it; or keep the call and throw the verdict away
   (`(void)Streaming_BeginConfigChange();`, one `(void)` away from an
   unused-variable warning); or keep the assignment and delete only the
   `if (claim != STREAM_CFG_CLAIM_OK) return ...;` arm, so the verdict is
   STORED and never read. All seven commands still "go through the claim
   path" and none of them refuses anything.
3. **Reorder the helper** to take the claim, release it, and dispatch the
   command body afterwards (#864). Both calls are still there and every setter
   still routes through them, so 1 and 2 both pass -- while the command that
   was supposed to be protected runs with nothing held.
4. **Gut the primitive** -- leave `Streaming_BeginConfigChange()` returning
   `STREAM_CFG_CLAIM_OK` without setting its busy flag, set that flag outside
   the critical section that makes the test-and-set atomic, or set it there
   without the flag being read there AT ALL (#864). Checks 1-3 all read
   `SCPIInterface.c`, so every one of them passes.

   Read that last clause narrowly, because it is narrow: it separates a set
   from a set-beside-a-read. A `Begin` that grants unconditionally while the
   flag is mentioned in the section for any other reason -- another arm, a
   `(void)` cast, a log line -- passes. See "What a green run does NOT mean".

This checker fails on all four. 4 lives in `streaming.c`, which is why the CI
gate triggers on `firmware/src/services/streaming.*` as well -- a trigger that
until #864 fired on a file the checker asserted nothing about.

5. **Open the interlock** (#977) -- the claim above is not the only one guarding
   streaming setup. `Streaming_BeginSessionStart` is a SECOND claim, taken by
   `SYSTem:STReam:START`, `SYST:STR:THRoughput` and `SYST:STR:WIFI:FINd?`, and
   BOTH families reach `PrepareStreamingBuffers`, which re-carves the single
   streaming pool and installs the new pointers into seven subsystems. Until
   #977 neither `Begin` looked at the other's flag, so a `SYST:MEM:AUTO` could
   re-partition while a finder was midway through installing the previous
   partition's pointers. Each `Begin` now also refuses while the OTHER flag is
   set -- two conditions in two functions, which is precisely the arrangement
   that produced the gap, so this checker gates both of them:

   * `Streaming_BeginConfigChange` READS the session-start flag inside its
     single critical section, and
   * `Streaming_BeginSessionStart` READS the config-change flag inside its own,
   * plus the session-start claim being a real test-and-set in its own right
     (set inside one critical section that also reads it) and released by
     `Streaming_EndSessionStart` -- a half of this file's subject matter that
     nothing anywhere checked before #977.

   Delete EITHER direction and the tree goes red; the two arms are asserted
   independently, so half the property cannot stand in for the whole. Checks
   1-4 all pass on a tree with the interlock removed -- the pre-#977 tree
   passes every one of them.

   Inside, not merely present: a cross-test hoisted ABOVE `taskENTER_CRITICAL`
   is a TOCTOU (the other transport takes its claim between the read and the
   take), and is refused.

## Positional reasoning, and where it stops

Properties 3 and 4 are about position, and position is only meaningful against
ONE opener and ONE closer. "Between the first opener and the last closer" is NOT
"inside a region" -- the gap BETWEEN two regions satisfies it. Both were first
written that way here and both were defeatable (round 1 of PR #894, found
independently by the codex leg and Qodo `/agentic_review`).

Anything other than exactly one of each is therefore REFUSED rather than passed
on a looser bound. Two of each is the unsound case. An UNBALANCED count -- one
opener with a second closer on an early-return path -- is correct C, and is
refused only because deciding it needs control flow: the extra closer may sit
before or after the item depending on which branch runs. The refusal prints the
counts so the message distinguishes the two. #896 tracks it.

Being exact about property 4's last clause: it establishes that the flag is
READ inside the same critical section that sets it. It does not establish that
the read is what gates the grant -- regex cannot show that. It is the
difference between a plain set and a test-and-set, which is the mutation that
was getting through.

## What a green run does NOT mean

There is no control flow here and no reachability, and that bounds EVERY
property, not only the dead-call case above. Known and filed as #896:

* Property 2's verdict requirement shows the verdict is READ, not BRANCHED
  ON. Passing it to another function counts, so
  `LOG_I("claim=%u", Streaming_BeginConfigChange());` above an unconditional
  dispatch passes.
* Property 4's read requirement is satisfied by ANY mention of the flag in
  the section, gating or not: a read in the non-granting arm, a read after the
  set, a `(void)flag;`, or a log line's format argument. Instrument
  `Streaming_BeginConfigChange` once and the arm is disarmed for good.
* Property 5's cross-read requirement inherits that limit exactly. It shows
  each `Begin` MENTIONS the other claim's flag inside its critical section --
  not that the mention REFUSES anything. `(void)gSessionStartBusy;` there
  satisfies it. What it does catch is the honest regression: the arm being
  deleted, or moved out of the section, which is how the gap existed in the
  first place.
* Property 5 says nothing about the two claims being the only two. A third
  path to `PrepareStreamingBuffers` that takes neither claim is invisible here,
  because this file reads the primitives, not the callers.
* Property 4 says nothing about what the grant is CONDITIONED on. Delete
  `Streaming_BeginConfigChange`'s `if (pStreamCfg->IsEnabled ||
  pStreamCfg->Running)` arm and it hands the claim out mid-session, with the
  flag still set, in the section, and read.
* Property 3 cannot see branches. A helper that releases the claim only on the
  body's success path passes and leaks `gCfgChangeBusy`, which then refuses
  every later `SYST:STR:START`.
* A dead branch satisfies 3 and 4 as readily as 1 -- an `End` whose only clear
  sits inside `if (0)`, or a `Begin` that sets then immediately clears.

Closing these means real reachability analysis, i.e. a different tool. The
honest description of this one is: it catches an honest regression, not a
determined or half-finished refactor.

Property 6 (#896) closes the first, the fifth and the sixth for every
claim-TAKER, the helper included. Its shape needs the verdict branched on and
refused immediately, a body that cannot leave, and one release, so a LOG_I
verdict, a success-path-only release, and a dead `if (0)` release are all
refused there. The primitive-side items (properties 4 and 5) are unchanged.

## #896's recorded limits, and where each one stands

#896's comments enumerated the limits that the PR #894, #900 and #901 audits
found. They are kept here, one line each, so the issue can carry only the
scope gap:

| item | what | status |
|---|---|---|
| (a)(f)(h) | a discarded verdict through `case`, a label, or an un-braced `if`/`else`/`while`/`do` | closed for every taker by property 6's shape; `_discards` itself unchanged |
| (b) | a verdict overwritten, then tested | closed by property 6 (nothing may sit between the take and its test) |
| (c) | an unevaluable RHS in the primitive counted as a SET | deliberate: the safe direction (a missed clear is a loud red) |
| (d) | the primitive's flag READ but not gating | open: needs control flow (properties 4-5) |
| (e) | assignment-in-condition (`if ((v = Begin()) != OK)`) | correct C; property 6 refuses it until it is reviewed |
| (g)(k)(l) | predicates of properties 1-5 with no self-test arm; no floor on the self-test count | pre-existing, unchanged |
| (i) | `(*body)(context)` dispatch | property 6 refuses it with an accurate message; property 3's message is still wrong for it |
| (j) | the helper's parameter written `scpi_command_callback_t body` | property 6 accepts it; property 3 still refuses it with a false message (a false red, not live) |
| (m) | a POSITIONAL `{"PATTERN", Callback}` table row silently skipped | fixed in #896: any row inside the command table without `.pattern =` is counted unreadable |
| (n) | the `_joined` comment claims adjacent literal concatenation appears in the table | cosmetic, unchanged (0 such rows) |
| #900 1-5 | the primitive's missing-side message and `claim_flag` candidate coverage | unchanged (properties 4-5) |
| #901 | PR #901's parser work | not merged; its fixtures are re-aimed at property 6's self-test (every discard red) |

## Why it is a source check and not a bench test

`test_857_mem_guard_claim.py`'s race arm is the only arm that separates a real
claim from a plain stream-state guard, and it can only hammer `SYST:MEM:AUTO`:
the race needs the claim held long enough to land inside, and AUTO is the only
one of the seven that holds it across work -- `SCPI_MemAutoBalanceClaimed` runs
`PrepareStreamingBuffers` (~1 s quiesce), while the other six are a parse, a
range check and one scalar store. Rotating the hammer to those six would miss a
window that does not exist and report a false negative, so the coverage gap
cannot be closed from the bench (test-suite #246).

It is closed here instead, where the property actually lives, at no bench cost.

What it deliberately does NOT do (#864(3)): reachability. A dead call --
`if (0) return SCPI_MemRunClaimed(...);` above a direct unclaimed call --
satisfies the routing check. Detecting that means real reachability analysis
rather than regex, and it requires deliberate sabotage that a reviewer sees.
Resisting a hostile author is a different goal from catching an honest
regression, and only the second one is worth this tool's complexity budget.

Run:
    python3 tools/lint/scpi_claim_path.py
    python3 tools/lint/scpi_claim_path.py --self-test
"""

import argparse
import itertools
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cdef import open_hook_rows            # noqa: E402
# Reused rather than re-implemented: SCPIInterface.c has commented-out
# `.pattern` entries, so a checker that does not strip comments counts
# commands that are not shipped. `_REGISTRATION` / `_joined` handle adjacent
# string-literal concatenation, which is legal C and appears in that table.
from scpi_wiki_sync import (               # noqa: E402
    strip_c_comments, _joined, is_form_of, _short_form,
)

# A table row, e.g. `{.pattern = "A", .callback = X,}`. Rows contain no nested
# braces, so a non-greedy brace pair is an exact row match.
#
# NOT scpi_wiki_sync's `_REGISTRATION`: that one requires `.pattern` to be
# IMMEDIATELY followed by `.callback`. Designated initializers are legal in any
# order, so `{.callback = X, .pattern = "..."}` is a valid registration it does
# not match -- and a setter this checker never examines is exactly the silent
# pass it exists to prevent (pre-merge audit on PR #863). Each field is found
# independently within the row instead.
_ROW = re.compile(r"\{([^{}]*)\}")
_ROW_PATTERN = re.compile(r'\.pattern\s*=\s*((?:"[^"]*"\s*)+)')
_ROW_CALLBACK = re.compile(r"\.callback\s*=\s*([A-Za-z_]\w*)\s*(?:,|$)")
_ROW_PATTERN_FIELD = re.compile(r"\.pattern\s*=")
_ROW_NULL = re.compile(r"\.pattern\s*=\s*NULL\b")

CLAIM_HELPER = "SCPI_MemRunClaimed"
CLAIM_BEGIN = "Streaming_BeginConfigChange"
SESSION_BEGIN = "Streaming_BeginSessionStart"
CLAIM_END = "Streaming_EndConfigChange"
# The READ side of the claim, in the streaming source. Used to discover the
# flag name rather than hard-coding it, so a rename is followed instead of
# silently disarming the assertions below (#864).
CLAIM_READER = "Streaming_ConfigChangeInProgress"
# #977: the OTHER claim in the same file, which this one must interlock with.
START_BEGIN = "Streaming_BeginSessionStart"
START_END = "Streaming_EndSessionStart"
# #1353: the mid-stream gate's in-flight count is read by START_BEGIN (a start
# refuses BUSY while a gated command runs on the other transport) and released
# by this function's decrement. It is a COUNT, not a claim flag, so it is
# subtracted from the session-start candidates by this handle -- see
# session_start_flag.
GATE_EXIT = "Streaming_ExitGatedCommand"
TASK_ENTER = "taskENTER_CRITICAL"
TASK_EXIT = "taskEXIT_CRITICAL"
# The namespace, as NODES rather than one spelling. libscpi gives each node
# exactly two legal spellings -- the full node, or the node truncated at its
# first lowercase letter (CLAUDE.md, "SCPI Abbreviation Rule"; the authority is
# matchPattern in libscpi/src/utils.c). Each node is independently full or
# short, so `SYSTem:MEMory:` has FOUR legal spellings and a registration may
# use any of them.
#
# Matching only the full spelling meant an abbreviated row -- a legal command
# libscpi accepts -- was not recognised as a memory setter and was never
# examined, while the summary still reported having checked them all
# (pre-merge audit on PR #863). All 14 current registrations use the full
# form, so this is a convention the checker was relying on rather than a
# constraint it could count on.
MEM_NODES = ("SYSTem", "MEMory")


def _node_spellings(node):
    """The legal spellings of one SCPI node: full, and truncated at the first
    lowercase letter. A node with no lowercase has exactly ONE spelling."""
    short = node
    for i, ch in enumerate(node):
        if ch.islower():
            short = node[:i]
            break
    return (node,) if short == node else (node, short)


def _mem_prefixes():
    """Every legal spelling of the `SYSTem:MEMory:` prefix."""
    out = [""]
    for node in MEM_NODES:
        out = [p + sp + ":" for p in out for sp in _node_spellings(node)]
    return tuple(sorted(set(out)))


MEM_PREFIXES = _mem_prefixes()

# The seven that existed when this checker was written. Used ONLY as a floor:
# a new setter must also claim (it is discovered from the table, not from this
# list), but dropping below seven means the table moved or the regex broke, and
# a checker that silently examines nothing is the failure this guards against.
KNOWN_MEM_SETTERS = 7

_STR_OR_CHAR = re.compile(r'"(?:\\.|[^"\\])*"' r"|'(?:\\.|[^'\\])*'", re.S)


def _blank(text):
    """`text` with string/char literals replaced by spaces, offsets preserved.

    Every call-form and assignment scan below runs on this, so a literal that
    merely SPELLS a call cannot satisfy one (pre-merge audit on PR #863).
    """
    return _STR_OR_CHAR.sub(lambda m: " " * len(m.group(0)), text)


def function_body(text, name):
    """The brace-delimited body of C function `name`, or None if not found.

    `text` must already have comments stripped. String and character literals
    are blanked before brace counting so a brace inside a literal -- e.g. a
    format string -- cannot unbalance the scan.
    """
    # Anchored to a line that STARTS with a return type, because the bare
    # form `\bNAME\s*\([^;{]*\)\s*\{` also matches a CALL inside a
    # condition: in `if (foo(a)) {` the group can absorb `a)` and take the
    # outer `)` before the brace, so a call would be read as a definition and
    # the wrong body returned. A prototype is still excluded -- it ends in `;`,
    # which `[^;{]*` cannot cross.
    sig = re.search(r"(?m)^[A-Za-z_][\w \t\*]*\b%s\s*\([^;{]*\)\s*\{"
                    % re.escape(name), text)
    if not sig:
        return None
    start = text.index("{", sig.start())
    masked = _STR_OR_CHAR.sub(lambda m: " " * len(m.group(0)), text)
    depth = 0
    for i in range(start, len(masked)):
        if masked[i] == "{":
            depth += 1
        elif masked[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
    return None


def _calls(body, name):
    """True iff `body` CALLS `name`, rather than merely mentioning it.

    A raw substring test passes a body that only names the helper -- e.g.
    `const char *marker = "SCPI_MemRunClaimed";` beside a direct call to the
    unclaimed inner body. That reports OK on a setter with no claim at all
    (pre-merge audit on PR #863). String literals are blanked first so a
    mention inside one cannot satisfy the call form either.
    """
    return re.search(r"\b%s\s*\(" % re.escape(name), _blank(body)) is not None


def _call_positions(body, name):
    """Offsets of every CALL to `name` in `body`, in order.

    Same call form as `_calls`, but positional: three of the properties below
    are about ORDER, not presence, and presence alone passes a helper that
    takes the claim and releases it around nothing (#864).
    """
    return [m.start() for m in
            re.finditer(r"\b%s\s*\(" % re.escape(name), _blank(body))]


def dispatch_param(text, name):
    """Name of the function-POINTER parameter of C function `name`, or None.

    Discovered from the signature rather than hard-coded, for the same reason
    as CLAIM_READER: the checker should follow a rename, not stop asserting.
    """
    sig = re.search(r"(?m)^[A-Za-z_][\w \t\*]*\b%s\s*\(([^;{]*)\)\s*\{"
                    % re.escape(name), text)
    if not sig:
        return None
    m = re.search(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)\s*\(", sig.group(1))
    return m.group(1) if m else None


# What counts as clearing the flag. `false` and `0x0` are here because the flag
# is only required to be `static volatile` -- retyping it `bool` is an ordinary
# refactor, and a checker that then reported "never clears" would be a false
# red on correct code.
_ZERO_RHS = re.compile(r"^(?:0[uUlL]*|0[xX]0+[uUlL]*|false)$")

# A file-scope declaration of `%s`. Both qualifier orders are legal C and the
# tree uses the first; accepting only it redded the gate on correct code (opus
# hunter, PR #894 round 2). `[\w\s\*]` cannot cross `=`, which is what keeps
# another declaration's INITIALISER from being offered as a candidate name.
_STATIC_VOLATILE = (r"(?:static\s+volatile|volatile\s+static)\s+"
                    r"[A-Za-z_][\w\s\*]*?\b%s\s*(?:=|;|\[)")


def _assignments(body, name):
    r"""[(offset, assigns_zero)] for every plain `name = <rhs>;` in `body`.

    `|=` and `&=` count: `flag |= 1u` sets and `flag &= 0` clears, and reading
    the first as "never sets" was worse than refusing -- the message actively
    misdescribed correct code (opus hunter, PR #894 round 2).

    `(?!=)` is what keeps comparisons out, and it is load-bearing: `flag == 0`
    is a read, and crediting it as a write would let a Begin that only TESTS
    the flag pass as one that takes it. A lookbehind excluding `!<>+-*/%&|^`
    was written beside it and removed as dead -- `\s*` consumes only
    whitespace, so `!=`, `>=` and `+=` cannot reach the operator in the first
    place, and no arm could tell the two versions apart.

    Only `=`, `|=` and `&=` are recognised. `&= ~MASK` -- the idiomatic
    bit-clear -- is NOT a clear here, because the only `&=` right-hand side
    this can evaluate is a literal zero. NOT handled, and known: a
    multi-declarator declaration
    (`static volatile uint32_t gA = 0u, gFlag = 0u;`) hides the second name
    from the declarator search, and a macro-wrapped write
    (`CLAIM_CLEAR(gFlag);`) is invisible here. Both would red the gate on
    correct code; neither occurs in this tree. See #896.
    """
    out = []
    for m in re.finditer(
            r"\b%s\s*(\|=|&=|=(?!=))\s*([^;]+);" % re.escape(name),
            _blank(body)):
        out.append((m.start(), _write_kind(m.group(1), m.group(2))))
    return out


def _unparen(rhs):
    """`rhs` with balanced outer parentheses peeled off."""
    r = rhs.strip()
    while len(r) > 1 and r[0] == "(" and r[-1] == ")":
        depth = 0
        for i, ch in enumerate(r):
            depth += (ch == "(") - (ch == ")")
            if depth == 0 and i < len(r) - 1:
                return r          # the leading `(` closes early: not wrapping
        r = r[1:-1].strip()
    return r


def _write_kind(op, rhs):
    """"set" | "clear" | None, for a binary flag.

    The operator matters, not only the value. Classifying `|=` and `&=` by
    their right-hand side alone credited `flag &= 1u` as taking the claim and
    `flag |= 0u` as releasing it, when both LEAVE THE FLAG AS IT WAS -- a
    checker certifying a Begin that never acquires (Qodo /agentic_review, PR
    #894 round 3). Only definite transitions count:

        =  0      clear        =  nonzero   set
        &= 0      clear        &= nonzero   neither (preserving)
        |= 0      neither      |= nonzero   set

    Parentheses are peeled first, or `flag = (0u)` reads as a set (same
    review). An RHS this cannot evaluate -- a macro, a variable -- is not zero,
    so it counts as a set and never as a clear: the safe direction, since a
    missed clear is a loud red and a wrongly-credited clear is a silent pass.
    """
    zero = bool(_ZERO_RHS.match(_unparen(rhs)))
    if op == "=":
        return "clear" if zero else "set"
    if op == "&=":
        return "clear" if zero else None
    return None if zero else "set"          # `|=`


def mem_setters(registrations):
    """Registered SYSTem:MEMory:* patterns that MUTATE config -> callbacks.

    Queries are excluded by the trailing `?`: they read and cannot corrupt a
    session's partition, so they are deliberately outside the claim.
    """
    return [(p, cb) for p, cb in registrations
            if p.startswith(MEM_PREFIXES) and not p.endswith("?")]


_TABLE_HEAD = re.compile(r"\bscpi_command_t\s+[A-Za-z_]\w*\s*\[[^\]]*\]\s*=\s*\{")


def _command_tables(text):
    """(start, end) span of each `scpi_command_t NAME[] = { ... }`
    initializer's contents, scanned past string and character literals."""
    out = []
    for m in _TABLE_HEAD.finditer(text):
        i, d = m.end(), 1
        while i < len(text) and d:
            ch = text[i]
            if ch in "\"'":
                j = i + 1
                while j < len(text) and text[j] != ch:
                    j += 2 if text[j] == "\\" else 1
                i = j
            elif ch == "{":
                d += 1
            elif ch == "}":
                d -= 1
            i += 1
        out.append((m.end(), i - 1))
    return out


def _top_level_split(row):
    """`row` split at commas outside parentheses, brackets and literals."""
    out, cur, d, i = [], [], 0, 0
    while i < len(row):
        ch = row[i]
        if ch in "\"'":
            j = i + 1
            while j < len(row) and row[j] != ch:
                j += 2 if row[j] == "\\" else 1
            cur.append(row[i:j + 1])
            i = j + 1
            continue
        if ch in "([":
            d += 1
        elif ch in ")]":
            d -= 1
        if ch == "," and d == 0:
            out.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
        i += 1
    out.append("".join(cur))
    return out


def parse_registrations(text):
    """-> (registrations, unparsed) from an already-comment-stripped table.

    Fields are read independently within each row, so either designated-
    initializer order works. `unparsed` counts rows that HAVE a `.pattern`
    field but from which a (pattern, callback) pair could not be recovered --
    reported rather than skipped, because a row this cannot read is a command
    it cannot check.
    """
    regs, unparsed = [], 0
    # #1486: rows behind a test-hook switch count as registered.
    text = open_hook_rows(text)
    tables = _command_tables(text)
    # One table. Rows in a second, unregistered table were counted as
    # registered commands (codex r5, PR #1450), and which table SCPI_Init
    # receives is not read here -- so more than one is unreadable.
    if len(tables) > 1:
        unparsed += len(tables) - 1
    # NO recognised table while command rows exist -- a compound literal, a
    # pointer initialiser -- would fall back to counting every row in the
    # file, registered or not (codex r6, PR #1450).
    if not tables and _ROW_PATTERN_FIELD.search(text):
        unparsed += 1
    # Anything in a table other than brace rows and commas -- a macro that
    # expands to a row -- is an entry this cannot read (codex r3, PR #1450).
    for a, b in tables:
        rest = _ROW.sub(" ", text[a:b]).replace(",", " ").split()
        # libscpi's own end marker, as the LAST entry only: nothing comes
        # after it, so it cannot shadow a row.
        if rest and rest[-1] == "SCPI_CMD_LIST_END" and \
                not _ROW.search(text[a:b][text[a:b].rfind("SCPI_CMD_LIST_END"):]):
            rest = rest[:-1]
        unparsed += len(rest)
    for rm in _ROW.finditer(text):
        row = rm.group(1)
        if tables and _ROW_PATTERN_FIELD.search(row) and \
                not any(a <= rm.start() < b for a, b in tables):
            unparsed += 1               # a command row outside the table
            continue
        if not _ROW_PATTERN_FIELD.search(row):
            # A POSITIONAL row -- `{"PATTERN", Callback}`, or with the pattern
            # split across adjacent literals or spelled by a macro -- is legal
            # C for scpi_command_t and registers a command exactly like a
            # designated one. Skipping it was a silent wrong pass (#896
            # comment (m)); a row without `.pattern` INSIDE a command table
            # is unreadable. Outside one (a string array) it is not a row.
            if any(a <= rm.start() < b for a, b in tables) or (not tables and re.match(
                    r'\s*(?:"(?:\\.|[^"\\])*"\s*)+,\s*[A-Za-z_]\w*\s*(?:,|$)',
                    row)):
                unparsed += 1
            continue
        # C keeps the LAST of two designated initializers for one field;
        # this reads the first. A second `.callback` made the census count
        # a row as held while a getter ran (codex r3, PR #1450). So two of
        # either field is unreadable, not resolved.
        if (len(re.findall(r"\.pattern\s*=", row)) > 1 or
                len(re.findall(r"\.callback\s*=", row)) > 1):
            unparsed += 1
            continue
        # Every element of a designated row must itself be designated. A
        # positional element after `.pattern = ...` initialises the NEXT
        # member -- `.callback` -- overriding the one this read (codex r4,
        # PR #1450).
        if any(e.strip() and not e.strip().startswith(".")
               for e in _top_level_split(row)):
            unparsed += 1
            continue
        # The pattern must be ONLY literals (or NULL): `"XCONF..." + 1` is a
        # pointer to a different string than the literal this reads (codex
        # r5, PR #1450 -- the .pattern sibling of r3's .callback rule).
        if not re.search(r'\.pattern\s*=\s*(?:(?:"(?:\\.|[^"\\])*"\s*)+|NULL)\s*(?:,|$)',
                         row):
            unparsed += 1
            continue
        if _ROW_NULL.search(row):
            # libscpi's findCommandHeader stops at the first NULL pattern, so
            # a NULL row with rows after it hides them from the device while
            # this would still count them (codex r4, PR #1450).
            if any(a <= rm.start() < b and _ROW.search(text, rm.end(), b)
                   for a, b in tables):
                unparsed += 1
            continue                      # libscpi's end-of-table sentinel
        pat, cb = _ROW_PATTERN.search(row), _ROW_CALLBACK.search(row)
        if pat and cb:
            regs.append((_joined(pat.group(1)), cb.group(1)))
        else:
            unparsed += 1
    return regs, unparsed


def check(source_text):
    """-> (problems, examined_count). Pure, so --self-test can drive it."""
    text = strip_c_comments(source_text)
    registrations, unparsed = parse_registrations(text)
    setters = mem_setters(registrations)
    problems = []

    if unparsed:
        problems.append(
            "%d command-table row(s) have a .pattern field this checker could "
            "not read. A row it cannot parse is a command it cannot check, so "
            "this fails rather than reporting on the rest." % unparsed)

    if not setters:
        problems.append(
            "no SYSTem:MEMory:* setters found in the command table -- the "
            "table moved or the registration regex broke. Refusing to report "
            "a pass on a file this checker could not read.")
        return problems, 0

    if len(setters) < KNOWN_MEM_SETTERS:
        problems.append(
            "found only %d SYSTem:MEMory:* setters, expected at least %d. "
            "If one was genuinely removed, lower KNOWN_MEM_SETTERS in this "
            "file and say why in the commit."
            % (len(setters), KNOWN_MEM_SETTERS))

    # (1) every setter routes through the shared helper
    for pattern, callback in sorted(setters):
        body = function_body(text, callback)
        if body is None:
            problems.append(
                "%s -> %s(): could not find that function to check it"
                % (pattern, callback))
        elif not _calls(body, CLAIM_HELPER):
            problems.append(
                "%s -> %s() does not go through %s(), so it can mutate the "
                "memory config while a session is arming or running (#857)."
                % (pattern, callback, CLAIM_HELPER))

    # (2) the shared helper still actually claims. Without this, (1) passes
    # while every command claims nothing -- all seven routed through a helper
    # that no longer holds the exclusion.
    helper = function_body(text, CLAIM_HELPER)
    if helper is None:
        problems.append(
            "%s() not found -- every setter above was checked for a call to a "
            "function that does not exist." % CLAIM_HELPER)
    else:
        for needed, why in ((CLAIM_BEGIN, "take"), (CLAIM_END, "release")):
            if not _calls(helper, needed):
                problems.append(
                    "%s() does not call %s(), so it does not %s the claim -- "
                    "routing through it protects nothing."
                    % (CLAIM_HELPER, needed, why))
        verdict = (_verdict_used(helper, CLAIM_BEGIN)
                   if _calls(helper, CLAIM_BEGIN) else None)
        if verdict:
            problems.append(
                "%s() %s %s(): a claim that is taken but whose verdict is "
                "never looked at refuses nothing, so every setter runs "
                "mid-session while checks above still pass. Every shape here "
                "is a one-line refactor away -- delete the rejection arm, cast "
                "the call away, or silence the now-unused variable with "
                "`(void)claim;` (#864, PR #894 rounds 2-4)."
                % (CLAIM_HELPER, verdict, CLAIM_BEGIN))
        problems.extend(_helper_order_problems(text, helper))

    return problems, len(setters)


# Positional reasoning is only sound over ONE region. Given several, "between
# the first opener and the last closer" is not "inside a region" -- the gap
# BETWEEN two regions satisfies it. Both the claim pair and the critical
# section were written that way and both were defeatable (Qodo /agentic_review
# and the codex leg on PR #894, independently). Rather than grow a matcher,
# more than one region is treated as beyond what this checker can reason about
# and REFUSED, which is the same stance it takes on a table row it cannot read.
_ONE_REGION = (
    "%(who)s contains %(counts)s. Positional containment is only decidable "
    "against exactly ONE opener and ONE closer, so this refuses rather than "
    "reporting a pass it did not establish (#864). TWO of each is the unsound "
    "case -- %(defeat)s. An UNBALANCED count (one opener, an extra closer on "
    "an early-return path) is correct C and is refused only because deciding "
    "it needs control flow this checker does not have: the extra closer may "
    "sit before or after the %(item)s depending on the branch. Both are "
    "refused, and the counts above say which you have. See #896.")


def _stmt_prefix(blanked, pos):
    """The text between the previous statement boundary and `pos`, stripped."""
    cut = max(blanked.rfind(";", 0, pos), blanked.rfind("{", 0, pos),
              blanked.rfind("}", 0, pos))
    return blanked[cut + 1:pos].strip()


# A statement prefix that means "the value goes nowhere". Enumerated rather
# than described as "empty", because a standalone discarded call does NOT
# always have an empty prefix -- a label and a `for` init clause were both
# credited as uses when this said "empty means the call stands alone"
# (opus verifier, PR #894 round 4). `(void)` is not special: any bare cast
# throws the value away just as thoroughly.
_CAST_ONLY = re.compile(r"\(\s*[A-Za-z_][\w\s\*]*\)")
_LABEL_ONLY = re.compile(r"[A-Za-z_]\w*\s*:")
_FOR_INIT = re.compile(r"\bfor\s*\($")


def _discards(prefix):
    """True iff a value produced at this statement prefix goes nowhere."""
    return (prefix == ""
            or _CAST_ONLY.fullmatch(prefix) is not None
            or _LABEL_ONLY.fullmatch(prefix) is not None
            or _FOR_INIT.search(prefix) is not None)


def _verdict_used(body, name):
    """-> None if every call to `name` has its verdict looked at, else a reason.

    Two ways to drop it, and the second is the one that got through first:

    * DISCARD -- the value goes nowhere: a bare statement, a bare cast
      (`(void)`, and equally `(int)`), a labelled statement, or a `for` init
      clause.
    * STORE AND IGNORE -- `claim = Begin();` and then nothing INSPECTS `claim`.
      Treating the assignment as consumption meant deleting only the
      `if (claim != STREAM_CFG_CLAIM_OK) return ...;` arm still passed (Qodo,
      round 3); then `(void)claim;` -- the very thing this check's own message
      described -- still passed, because a discarding cast is textually a read
      (opus verifier, round 4). A read whose own prefix discards does not
      count as an inspection.

    A call used inline -- in an `if`, in a `return` -- is a use.

    KNOWN LIMIT: passing the verdict to another function counts as a use, so
    `LOG_I("claim=%u", Streaming_BeginConfigChange());` followed by an
    unconditional dispatch passes. Separating "inspected" from "branched on"
    is control flow, which this checker does not have. #896.
    """
    b = _blank(body)
    for m in re.finditer(r"\b%s\s*\(" % re.escape(name), b):
        prefix = _stmt_prefix(b, m.start())
        if _discards(prefix):
            return "discards the result of"
        target = re.search(r"([A-Za-z_]\w*)\s*=$", prefix)
        if target:
            var = target.group(1)
            after = b.find(";", m.start())
            if after < 0:
                after = m.start()
            inspected = any(
                x.start() > after and not _discards(_stmt_prefix(b, x.start()))
                for x in re.finditer(r"\b%s\b" % re.escape(var), b))
            if not inspected:
                return "stores but never inspects the verdict of"
    return None


def _helper_order_problems(text, helper):
    """#864(2): the dispatch must happen BETWEEN the take and the release.

    Presence of both calls is what (2) above establishes, and presence is not
    the property. Rewritten as take -> release -> dispatch, the helper still
    calls both, every setter still routes through it, and the command runs
    with no claim held -- a plausible refactor accident rather than sabotage,
    which is why it gets a guard and #864(3)'s dead-call case does not.
    """
    problems = []
    param = dispatch_param(text, CLAIM_HELPER)
    begins = _call_positions(helper, CLAIM_BEGIN)
    ends = _call_positions(helper, CLAIM_END)
    if param is None:
        problems.append(
            "%s() has no function-pointer parameter, so where it dispatches "
            "the command body could not be located and the claim's position "
            "around that dispatch is UNVERIFIED. Refusing to report a pass on "
            "a property this checker could not establish." % CLAIM_HELPER)
        return problems
    if not begins or not ends:
        return problems           # already reported as a missing call, above
    if len(begins) != 1 or len(ends) != 1:
        problems.append(_ONE_REGION % {
            "who": "%s()" % CLAIM_HELPER,
            "item": "dispatch",
            "counts": "%d %s() and %d %s()"
                      % (len(begins), CLAIM_BEGIN, len(ends), CLAIM_END),
            "defeat": "a helper with two claim pairs can dispatch between "
                      "them, inside first-Begin..last-End and outside every "
                      "claim",
        })
        return problems
    begin_pos, end_pos = begins[0], ends[0]
    dispatches = _call_positions(helper, param)
    if not dispatches:
        problems.append(
            "%s() has no visible call to its %s() parameter, so either it "
            "takes and releases the claim around no work at all, or the "
            "dispatch goes through a local copy this checker cannot follow. "
            "Either way the claim's position around it is UNVERIFIED (#864)."
            % (CLAIM_HELPER, param))
    elif end_pos < begin_pos:
        problems.append(
            "%s() calls %s() before %s(): the claim is released before it is "
            "taken, so nothing is held across the dispatch (#864)."
            % (CLAIM_HELPER, CLAIM_END, CLAIM_BEGIN))
    elif not all(begin_pos < d < end_pos for d in dispatches):
        problems.append(
            "%s() dispatches %s() outside the claim -- every call must fall "
            "between %s() and %s(), or the command it wraps runs unclaimed "
            "(#864)." % (CLAIM_HELPER, param, CLAIM_BEGIN, CLAIM_END))
    return problems


# --------------------------------------------------------------------------
# #864(1) residual: the claim PRIMITIVE, in the streaming source.
#
# The CI gate already re-runs when streaming.* changes (PR #863 added the
# trigger). Triggering was only ever the necessary half: everything above
# reads SCPIInterface.c and establishes that the helper CALLS Begin/End, so a
# Begin that returned STREAM_CFG_CLAIM_OK without taking an exclusion passed
# the whole gate while the summary line still said the setters take the claim.
# A gate that runs on a file it asserts nothing about is the same defect this
# checker exists to catch, one level up -- so the trigger now has something to
# do when it fires.
# --------------------------------------------------------------------------
def claim_flag(text):
    """-> (flag_name, None) | (None, reason). Comment-stripped text.

    Discovered by intersecting the identifiers the READER mentions with the
    file's `static volatile` declarations, rather than hard-coded: a hard-coded
    name turns into a silent pass the moment someone renames the variable,
    which is precisely the failure mode being guarded against.
    """
    reader = function_body(text, CLAIM_READER)
    if reader is None:
        return None, (
            "%s() not found in the streaming source, so the flag the claim "
            "turns on could not be identified and %s()/%s() were NOT checked."
            % (CLAIM_READER, CLAIM_BEGIN, CLAIM_END))
    cands = set()
    for m in re.finditer(r"\b([A-Za-z_]\w*)\b", _blank(reader)):
        name = m.group(1)
        # The name must be the DECLARATOR, not an initialiser: `[\w\s\*]`
        # cannot cross the `=`, so `static volatile bool gNeedSharedScan =
        # false;` does not offer `false` as a candidate. Before this anchor it
        # did, and a reader gutted to `return false;` was then reported against
        # the name "false" -- the right verdict carried by a message that named
        # the wrong thing, which is the shape of finding this file exists to
        # refuse in others.
        #
        # This is the ONLY filter. A keyword blocklist was written here first
        # and then removed: with the anchor in place no arm could tell the two
        # apart, so it was defensive code that could not fail -- and a check
        # that cannot fail is what this checker is about.
        if re.search(_STATIC_VOLATILE % re.escape(name), text):
            cands.add(name)
    if len(cands) != 1:
        return None, (
            "%s() reads %d file-scope `static volatile` variable(s) -- this "
            "checker needs exactly one to follow the claim flag through %s() "
            "and %s(). Found: %s."
            % (CLAIM_READER, len(cands), CLAIM_BEGIN, CLAIM_END,
               ", ".join(sorted(cands)) or "none"))
    return cands.pop(), None


def _reads_in(body, name, lo, hi):
    """True iff the claim flag is READ in (lo, hi), not only written.

    A call to CLAIM_READER counts. Testing through the public accessor instead
    of touching the raw global is an ordinary DRY refactor and is if anything
    the better shape; rejecting it told the author their test-and-set was "a
    plain set", which was simply false (opus verifier, PR #894 round 2).

    KNOWN LIMIT, and it is not small: ANY mention counts, including a
    diagnostic one. A `LOG_D(..., "%u", flag)` inside the section satisfies
    this permanently, so a later deletion of the real test would pass. See
    #896 -- distinguishing a gating read from an incidental one needs control
    flow, which this checker does not have.
    """
    written = {pos for pos, _ in _assignments(body, name)}
    reads = [m.start() for m in re.finditer(r"\b%s\b" % re.escape(name),
                                            _blank(body))
             if m.start() not in written]
    reads += _call_positions(body, CLAIM_READER)
    return any(lo < pos < hi for pos in reads)


def _reads_name_in(body, name, lo, hi):
    """True iff `name` is MENTIONED (not assigned) at a position in (lo, hi).

    The strict twin of `_reads_in`: it does NOT credit a call to CLAIM_READER.
    Used where the accessor would be the WRONG spelling. CLAIM_READER answers
    "is a CONFIG change in flight", so crediting it as a read of the
    SESSION-START flag would pass a Begin that never looks at its own claim --
    and crediting it inside Streaming_BeginConfigChange would let that function
    satisfy the interlock by reading its own flag through the accessor.

    Same known limit as `_reads_in` and for the same reason (#896): ANY mention
    counts, a diagnostic one included, because separating a gating read from an
    incidental one needs control flow this checker does not have.
    """
    written = {pos for pos, _ in _assignments(body, name)}
    return any(lo < m.start() < hi
               for m in re.finditer(r"\b%s\b" % re.escape(name), _blank(body))
               if m.start() not in written)


def _single_section(who, body):
    """-> (lo, hi, None) | (None, None, problem) for a claim-taking function.

    Factored out because #977 needs the same "exactly one critical section"
    reasoning for Streaming_BeginSessionStart that CLAIM_BEGIN already gets, and
    a second hand-written copy is how two rules drift apart -- which is the
    defect #977 itself was filed for, one level up.
    """
    enters = _call_positions(body, TASK_ENTER)
    exits = _call_positions(body, TASK_EXIT)
    if not enters or not exits:
        return None, None, (
            "%s has no %s()/%s() around its test-and-set. Granting a claim is a "
            "read-modify-write (test the flag, then set it), which is NOT atomic "
            "on PIC32MZ, so both SCPI transports can be granted it at once "
            "(docs/MCU_REFERENCE.md, Atomicity & Concurrency Rules)."
            % (who, TASK_ENTER, TASK_EXIT))
    if len(enters) != 1 or len(exits) != 1:
        return None, None, _ONE_REGION % {
            "who": who,
            "item": "assignment",
            "counts": "%d %s() and %d %s()"
                      % (len(enters), TASK_ENTER, len(exits), TASK_EXIT),
            "defeat": "a flag assigned between two disjoint sections is inside "
                      "first-enter..last-exit and inside neither section",
        }
    return enters[0], exits[0], None


# --------------------------------------------------------------------------
# #977: the INTERLOCK between the two claims.
#
# Everything above establishes that the config-change claim is a real
# test-and-set and that all seven SYSTem:MEMory:* setters route through it. It
# says nothing about the OTHER claim in the same file -- the session-start claim
# (#850) that SYST:STR:START, SYST:STR:THRoughput and SYST:STR:WIFI:FINd? hold
# -- and before #977 the two did not exclude each other at all. Both families
# reach SCPIInterface.c's PrepareStreamingBuffers, which re-carves the single
# streaming pool and installs the new pointers into seven subsystems, so a
# SYST:MEM:AUTO could re-partition underneath a finder that was midway through
# installing the previous partition's.
#
# The fix is two conditions -- each Begin also refuses while the OTHER flag is
# set -- and two conditions in two functions are exactly the arrangement that
# produced the gap. That is what this section gates: delete either one and the
# tree goes red, instead of going quiet.
# --------------------------------------------------------------------------
def session_start_flag(text, cfg_flag):
    """-> (flag_name, None) | (None, reason). Comment-stripped text.

    Discovered, not hard-coded, for the same reason `claim_flag` is: a
    hard-coded name becomes a silent pass the moment someone renames the
    variable. There is no public reader for this claim to discover it through
    (and there deliberately is not -- see Streaming_ConfigChangeInProgress's
    warning in streaming.c), so the anchor is START_BEGIN's own body: the
    `static volatile` file-scope names it mentions, minus the config flag it
    mentions BECAUSE of the interlock.

    The config flag is subtracted by TWO independent handles -- the name
    `claim_flag` found through the reader, and whatever CLAIM_END releases --
    because the first one is not always available. A reader gutted to `return
    false;` leaves `cfg_flag` None, and without the second handle the config
    flag would then look like a second candidate here and disarm this whole
    section on a mutation aimed at the other one.

    Exactly one is required. Two would make every positional verdict below
    ambiguous, and this file's stance on an ambiguous input is to refuse rather
    than pick one and report a pass it did not establish. Note the subtraction
    is by NAME, not by "is it assigned here": discovering the flag as "the one
    START_BEGIN writes" would have been tidier and is wrong, because it makes a
    Begin that never writes its flag -- the exact regression this checks for --
    undiscoverable instead of red.
    """
    begin = function_body(text, START_BEGIN)
    if begin is None:
        return None, (
            "%s() not found in the streaming source. It is the session-start "
            "claim SYSTem:STReam:START, SYST:STR:THRoughput and "
            "SYST:STR:WIFI:FINd? take, and #977 requires it to interlock with "
            "%s() -- neither could be checked." % (START_BEGIN, CLAIM_BEGIN))
    # #1353: the gate's in-flight COUNT, identified by what GATE_EXIT does to
    # it -- a decrement. By name, through a named function, like the config
    # flag above: a counter START_BEGIN reads that GATE_EXIT does NOT
    # decrement (the function renamed, gutted, or switched to a different
    # variable) stays a candidate and the ambiguity refusal below fires --
    # loud, never a silently picked flag.
    decremented_by_gate = set()
    gate_exit = function_body(text, GATE_EXIT)
    if gate_exit is not None:
        for m in re.finditer(
                r"(?:\b([A-Za-z_]\w*)\s*(?:--|-=)|--\s*([A-Za-z_]\w*)\b)",
                _blank(gate_exit)):
            decremented_by_gate.add(m.group(1) or m.group(2))
    released_by_cfg = set()
    cfg_end = function_body(text, CLAIM_END)
    if cfg_end is not None:
        for m in re.finditer(r"\b([A-Za-z_]\w*)\b", _blank(cfg_end)):
            if _assignments(cfg_end, m.group(1)):
                released_by_cfg.add(m.group(1))
    cands = set()
    for m in re.finditer(r"\b([A-Za-z_]\w*)\b", _blank(begin)):
        name = m.group(1)
        if cfg_flag is not None and name == cfg_flag:
            continue          # the interlock read, not this claim's own flag
        if name in released_by_cfg:
            continue          # the config claim's flag, by its other handle
        if name in decremented_by_gate:
            continue          # #1353's in-flight count, not a claim flag
        if re.search(_STATIC_VOLATILE % re.escape(name), text):
            cands.add(name)
    if len(cands) != 1:
        return None, (
            "%s() mentions %d file-scope `static volatile` variable(s) other "
            "than the config-change flag -- this checker needs exactly one to "
            "follow the session-start claim through %s() and %s(). Found: %s."
            % (START_BEGIN, len(cands), START_BEGIN, START_END,
               ", ".join(sorted(cands)) or "none"))
    return cands.pop(), None


def check_interlock(text, cfg_flag, cfg_begin):
    """-> problems for the session-start claim and the #977 interlock.

    `cfg_flag` may be None (the config flag was not identifiable); the
    session-start half is still checked, and the two interlock arms that need
    the config flag are reported as unverified rather than skipped silently.
    """
    problems = []
    start_flag, why = session_start_flag(text, cfg_flag)
    if start_flag is None:
        return [why]

    begin = function_body(text, START_BEGIN)
    end = function_body(text, START_END)
    if end is None:
        problems.append(
            "%s() not found in the streaming source, so the session-start claim "
            "is never released: one SYSTem:STReam:START and every later "
            "streaming command is refused until reboot (#977)." % START_END)
    elif not any(kind == "clear" for _, kind in _assignments(end, start_flag)):
        problems.append(
            "%s() never clears %s, so a session-start claim once taken is "
            "never released. Since #977 that refuses the SYSTem:MEMory:* "
            "family too, not only later starts." % (START_END, start_flag))

    lo, hi, why = _single_section("%s()" % START_BEGIN, begin)
    if why is not None:
        return problems + [why]

    sets = [pos for pos, kind in _assignments(begin, start_flag)
            if kind == "set"]
    if not sets:
        problems.append(
            "%s() never sets %s to a non-zero value, so it can report a claim "
            "it did not take -- two starts, or a start and a SYSTem:MEMory:* "
            "setter, would both be granted (#977)." % (START_BEGIN, start_flag))
    elif not all(lo < pos < hi for pos in sets):
        problems.append(
            "%s() sets %s outside its critical section -- the test-and-set must "
            "be bracketed by %s()/%s() to be atomic on PIC32MZ."
            % (START_BEGIN, start_flag, TASK_ENTER, TASK_EXIT))
    elif not _reads_name_in(begin, start_flag, lo, hi):
        problems.append(
            "%s() sets %s inside its critical section but never READS it there, "
            "so it is a plain set, not a test-and-set: two session starts on the "
            "two SCPI transports would both be granted the claim (#850). This "
            "establishes that the flag is read in the same section as the set -- "
            "NOT that the read gates the grant, which regex cannot show."
            % (START_BEGIN, start_flag))

    # The interlock itself. Each Begin must READ the other flag inside its own
    # single critical section -- inside, because a cross-test read before
    # taskENTER_CRITICAL is a TOCTOU: the other transport can take its claim
    # between the read and the take, which is the whole failure #977 closes.
    if cfg_flag is None:
        problems.append(
            "the #977 interlock could NOT be checked in either direction: the "
            "config-change flag was not identifiable (see the reason above), so "
            "neither %s() nor %s() could be shown to read it."
            % (CLAIM_BEGIN, START_BEGIN))
        return problems

    # START side: reading the config flag through CLAIM_READER is a legitimate
    # spelling of the same test (it is that flag's public accessor), so the
    # permissive `_reads_in` is correct here and only here.
    if not _reads_in(begin, cfg_flag, lo, hi):
        problems.append(
            "%s() never reads %s inside its critical section, so the #977 "
            "interlock is open in the START direction: a session start is "
            "granted while a SYSTem:MEMory:* or cap-input setter holds the "
            "config-change claim, and both reach PrepareStreamingBuffers, which "
            "re-carves the one streaming pool." % (START_BEGIN, cfg_flag))

    if cfg_begin is None:
        problems.append(
            "%s() not found, so the #977 interlock could not be checked in the "
            "config-change direction." % CLAIM_BEGIN)
        return problems
    clo, chi, why = _single_section("%s()" % CLAIM_BEGIN, cfg_begin)
    if why is not None:
        # Already reported by the config-change half above; do not duplicate
        # the message, only record that this arm could not run.
        problems.append(
            "the #977 interlock could not be checked in the config-change "
            "direction: %s() does not present a single critical section (see "
            "the refusal above)." % CLAIM_BEGIN)
    elif not _reads_name_in(cfg_begin, start_flag, clo, chi):
        problems.append(
            "%s() never reads %s inside its critical section, so the #977 "
            "interlock is open in the config-change direction: a SYST:MEM:AUTO "
            "is granted while a session start is preparing, and re-partitions "
            "the pool that start is installing pointers from."
            % (CLAIM_BEGIN, start_flag))
    return problems


def check_streaming(streaming_text):
    """-> (problems, flag_name_or_None) for the claim primitive itself."""
    text = strip_c_comments(streaming_text)
    flag, why = claim_flag(text)
    if flag is None:
        # #977: the session-start claim and the interlock are still checked --
        # an undiscoverable config flag must not silently disarm them too.
        return [why] + check_interlock(text, None,
                                       function_body(text, CLAIM_BEGIN)), None

    problems = []
    begin = function_body(text, CLAIM_BEGIN)
    end = function_body(text, CLAIM_END)
    for fn, body in ((CLAIM_BEGIN, begin), (CLAIM_END, end)):
        if body is None:
            problems.append(
                "%s() not found in the streaming source -- the SCPI helper "
                "calls it, so this checker cannot confirm the call does "
                "anything." % fn)
    if begin is None or end is None:
        return problems + check_interlock(text, flag, begin), flag

    sets = [pos for pos, kind in _assignments(begin, flag) if kind == "set"]
    if not sets:
        problems.append(
            "%s() never sets %s to a non-zero value, so it can report a claim "
            "it did not take. Every SYSTem:MEMory:* setter would then run "
            "unclaimed while the routing check above still passes (#864)."
            % (CLAIM_BEGIN, flag))
    else:
        enters = _call_positions(begin, TASK_ENTER)
        exits = _call_positions(begin, TASK_EXIT)
        if not enters or not exits:
            problems.append(
                "%s() sets %s with no %s()/%s() around it. Granting the claim "
                "is a read-modify-write (test the flag, then set it), which is "
                "NOT atomic on PIC32MZ, so both SCPI transports can be granted "
                "it at once (docs/MCU_REFERENCE.md, Atomicity & Concurrency Rules)."
                % (CLAIM_BEGIN, flag, TASK_ENTER, TASK_EXIT))
        elif len(enters) != 1 or len(exits) != 1:
            problems.append(_ONE_REGION % {
                "who": "%s()" % CLAIM_BEGIN,
                "item": "assignment",
                "counts": "%d %s() and %d %s()"
                          % (len(enters), TASK_ENTER, len(exits), TASK_EXIT),
                "defeat": "a %s assigned between two disjoint sections is "
                          "inside first-enter..last-exit and inside neither "
                          "section" % flag,
            })
        elif not all(enters[0] < pos < exits[0] for pos in sets):
            problems.append(
                "%s() sets %s outside its critical section -- the test-and-set "
                "must be bracketed by %s()/%s() to be atomic on PIC32MZ."
                % (CLAIM_BEGIN, flag, TASK_ENTER, TASK_EXIT))
        elif not _reads_in(begin, flag, enters[0], exits[0]):
            problems.append(
                "%s() sets %s inside its critical section but never READS it "
                "there, so it is a plain set, not a test-and-set: drop the "
                "`else if (%s != 0)` arm and two transports are both granted "
                "the claim while every other check here still passes (#864, "
                "codex leg on PR #894). This establishes that the flag is read "
                "in the same section as the set -- NOT that the read is what "
                "gates the grant, which regex cannot show."
                % (CLAIM_BEGIN, flag, flag))

    if not any(kind == "clear" for _, kind in _assignments(end, flag)):
        problems.append(
            "%s() never clears %s, so a claim once taken is never released and "
            "every later SYSTem:MEMory:* setter is refused for the rest of the "
            "session (#864)." % (CLAIM_END, flag))

    problems += check_interlock(text, flag, begin)

    return problems, flag


# --------------------------------------------------------------------------
# self-test: pure, no source tree needed
# --------------------------------------------------------------------------
_GOOD = '''
static scpi_result_t SCPI_MemRunClaimed(scpi_t *c, scpi_result_t (*b)(scpi_t *),
                                        const char *what) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) { return SCPI_RejectCfgClaim(c, 1, what); }
    scpi_result_t r = b(c);
    Streaming_EndConfigChange();
    return r;
}
static scpi_result_t SCPI_SetMemSdBuf(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_SetMemSdBufClaimed, "a{b}c");
}
static scpi_result_t SCPI_SetMemWifiBuf(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_SetMemWifiBufClaimed, "x");
}
static scpi_result_t SCPI_GetMemFree(scpi_t * context) { return SCPI_RES_OK; }
static const scpi_command_t scpi_commands[] = {
    {.pattern = "SYSTem:MEMory:SD:BUFfer", .callback = SCPI_SetMemSdBuf,},
    {.pattern = "SYSTem:MEMory:WIFI:BUFfer", .callback = SCPI_SetMemWifiBuf,},
    {.pattern = "SYSTem:MEMory:FREE?", .callback = SCPI_GetMemFree,},
};
'''

# The claim primitive, as it must look for the SCPI-side routing to mean
# anything. `gSomethingElse` is the declarator anchor's mutation target: its
# `= false` is the only identifier-shaped initialiser in this fixture, so it
# is the only one a loosened anchor could offer as a flag name. It changes no
# verdict here. Widen `[\w\s\*]` so it can cross `=` (to `[\w\s\*=]`, `.`, or
# `[^;]`) and FOUR arms go red -- the two `init_reader` arms and the two
# pre-existing `gutted_reader` arms below; delete this line and all four go
# green on that same broken anchor (60/60). The line therefore outlives any
# one of them: do NOT retire it alongside one. Retiring either pair AND
# deleting this line takes a caught loosening (56/58) to a silent pass
# (58/58).
#
# It buys that and no more: a class widened all the way to `[\s\S]` is caught
# with or without this line, and loosening the anchor's `\b` or its
# `(?:=|;|\[)` tail is caught by nothing. (#899; limits tracked in #896.)
#
# #977 added the session-start half. The fixture carries BOTH claims and the
# interlock between them, because that is now what "compliant" means: a
# _GOOD_STREAM with only the config claim would fail the checker it is supposed
# to be the clean baseline for.
_GOOD_STREAM = '''
static volatile bool gSomethingElse = false;
static volatile uint32_t gCfgChangeBusy = 0u;
static volatile uint32_t gSessionStartBusy = 0u;
static volatile uint32_t gGatedCommandsInFlight = 0u;

StreamingCfgClaim Streaming_BeginConfigChange(void) {
    StreamingRuntimeConfig* pCfg = BoardRunTimeConfig_Get(BOARDRUNTIME_STREAM);
    StreamingCfgClaim result;
    bool startHeld = false;
    taskENTER_CRITICAL();
    if (pCfg->IsEnabled || pCfg->Running) {
        result = STREAM_CFG_CLAIM_STREAMING;
    } else if (gCfgChangeBusy != 0u) {
        result = STREAM_CFG_CLAIM_BUSY;
    } else if (gSessionStartBusy != 0u) {
        result = STREAM_CFG_CLAIM_BUSY;
        startHeld = true;
    } else {
        gCfgChangeBusy = 1u;
        result = STREAM_CFG_CLAIM_OK;
    }
    taskEXIT_CRITICAL();
    if (startHeld) { LOG_E("refused"); }
    return result;
}

void Streaming_EndConfigChange(void) {
    gCfgChangeBusy = 0u;
}

bool Streaming_ConfigChangeInProgress(void) {
    return (gCfgChangeBusy != 0u);
}

StreamingStartClaim Streaming_BeginSessionStart(void) {
    StreamingStartClaim result;
    bool cfgHeld = false;
    taskENTER_CRITICAL();
    if (gSessionStartBusy != 0u) {
        result = STREAM_START_CLAIM_BUSY;
    } else if (gCfgChangeBusy != 0u) {
        result = STREAM_START_CLAIM_BUSY;
        cfgHeld = true;
    } else if (gGatedCommandsInFlight != 0u) {
        result = STREAM_START_CLAIM_BUSY;
    } else {
        gSessionStartBusy = 1u;
        result = STREAM_START_CLAIM_OK;
    }
    taskEXIT_CRITICAL();
    if (cfgHeld) { LOG_E("refused"); }
    return result;
}

void Streaming_EndSessionStart(void) {
    gSessionStartBusy = 0u;
}

void Streaming_ExitGatedCommand(void) {
    taskENTER_CRITICAL();
    if (gGatedCommandsInFlight != 0u) {
        gGatedCommandsInFlight--;
    }
    taskEXIT_CRITICAL();
}
'''

# --------------------------------------------------------------------------
# #896: EVERY config-change claim, in every SCPI source, by SHAPE.
#
# Everything above reads SCPIInterface.c and asserts the SYSTem:MEMory:*
# family, which by #896's count left 15 Streaming_BeginConfigChange() calls in
# SCPIADC.c and 2 in SCPIDIO.c unexamined while the gate still ran on every
# change to those files. Widening the old checks file by file would inherit
# their positional reasoning and its documented limits ("What a green run does
# NOT mean"). This section takes the census stance instead: every function that
# takes the claim must have ONE recognised shape, whose order is a property of
# the token sequence itself, or be on a reviewed list with a reason. An
# unrecognised shape FAILS CLOSED. A correct but unusual wrapper is therefore
# a red until a person reviews it -- deliberately: that is the price of a check
# whose green means the order was established rather than not contradicted.
#
# The recognised shape, over C tokens (comments removed, each literal one
# token, layout irrelevant; a preprocessor directive inside the function is
# refused, because the tokens would not say which branch is compiled):
#
#   { [declarations]
#     <TAKE>                 StreamingCfgClaim v = Streaming_BeginConfigChange();
#                            if (v != STREAM_CFG_CLAIM_OK) { return ...; }
#                         or if (Streaming_BeginConfigChange() != STREAM_CFG_CLAIM_OK)
#                                { return ...; }
#     <BODY>                 one or more statements, none of them a return,
#                            a goto, a longjmp, or a second Begin/End
#     Streaming_EndConfigChange();
#     return <identifier>; }
#
# Because BODY cannot leave, every path through it reaches the one release,
# and nothing runs after the release but the return: the order take -> work
# -> release holds by construction, with no control-flow analysis. The
# declarations before TAKE may only be plain declarations or the two runtime-
# config getters (BoardRunTimeConfig_Get / BoardConfig_Get), so work cannot
# be moved ahead of the claim either.
#
# Around the shapes, four facts the shapes rest on:
#
#   (a) WHERE the claim is taken: every call to Begin/End outside the claim
#       primitive's own file is in services/SCPI, which this section reads.
#   (b) WHAT a claim-holding wrapper dispatches is reachable ONLY through it:
#       a BODY that is a single dispatch (`r = X(args);`) records X, and so
#       does every function passed to a wrapper that dispatches through a
#       function-pointer parameter (SCPI_MemRunClaimed). X may be named only
#       by its definition, its prototypes and that one call. A command table
#       row naming X directly, or a second caller, is a red: it runs X with
#       no claim held.
#   (c) WHICH commands hold the claim: the table rows whose callback is a
#       claim-taker, or a thin caller `{ return TAKER(context, ...); }`, must
#       equal the reviewed list in scpi_claim_path-claimed.txt, in BOTH
#       directions. Removing a wrapper's claim -- the change #896 recorded as
#       passing the whole gate -- drops its row and reds. A new claim-holding
#       command reds until it is listed.
#   (d) The reviewed lists hold no stale entry.
#
# Out of scope, stated rather than implied: the session-start claim (#850)
# and the SD-manager claim (#829/#835) are separate primitives with their own
# callers; this section reads only the config-change claim. And it says
# nothing about which commands SHOULD take the claim -- (c) pins the set that
# does, so a change to it is a reviewed edit, not a silent one.
# --------------------------------------------------------------------------

SCPI_DIR = "firmware/src/services/SCPI"
FIRMWARE_SRC = "firmware/src"
CLAIM_PRIMITIVE_FILE = "firmware/src/services/streaming.c"
CLAIMED_LIST = "tools/lint/scpi_claim_path-claimed.txt"
REVIEWED_LIST = "tools/lint/scpi_claim_path-reviewed.txt"
CLAIM_OK = "STREAM_CFG_CLAIM_OK"
# Directories that cannot take the claim and are not read for (a)/(b).
_SKIP_DIRS = ("third_party", "libraries")
# What BODY may not contain: a way out between the take and the release, or a
# second claim region (positional reasoning is only sound over one).
_BODY_FORBIDDEN = frozenset(("return", "goto", "longjmp", "setjmp",
                             CLAIM_BEGIN, CLAIM_END))
_PREFIX_GETTERS = ("BoardRunTimeConfig_Get", "BoardConfig_Get")

_TOKEN = re.compile(r"[A-Za-z_]\w*|\d[\w.]*|->|\+\+|--|<<=|>>=|<<|>>|<=|>=|"
                    r"==|!=|&&|\|\||[-+*/%&|^]=|##|\S")
_PREPROC = re.compile(r"(?m)^[ \t]*#(?:[^\n]*\\\n)*[^\n]*")


def tokens(source):
    """C tokens of `source`: comments removed, each string/char literal one
    `__LIT__` token and each preprocessor directive one `__PP__` token, so a
    literal, a comment or a macro definition cannot form or break a shape."""
    text = strip_c_comments(source)
    text = _STR_OR_CHAR.sub(" __LIT__ ", text)
    # A directive becomes one __PP__ token rather than vanishing, so a
    # conditional INSIDE a claim-taking body is visible: dropping it would let
    # `#ifdef X` compile the take out while the tokens still read complete.
    text = _PREPROC.sub(lambda m: " __PP__ " + "\n" * m.group(0).count("\n"),
                        text)
    return _TOKEN.findall(text)


def functions(toks):
    """-> {name: (open_index, close_index, param_tokens)} for every function
    DEFINITION at file scope, plus `depth`, the brace depth of each token.

    A definition is `NAME ( ... ) {` at depth 0 whose NAME is not preceded by
    `=` (an initializer). Brace depth is counted over the whole stream, so a
    definition's body is the matching brace pair."""
    depth, d = [], 0
    for t in toks:
        if t == "}":
            d -= 1
        depth.append(d)
        if t == "{":
            d += 1
    out = {}
    i = 0
    n = len(toks)
    while i < n:
        if toks[i] == "{" and depth[i] == 0 and i > 0 and toks[i - 1] == ")":
            # walk back to the matching `(`
            j, p = i - 1, 0
            while j >= 0:
                if toks[j] == ")":
                    p += 1
                elif toks[j] == "(":
                    p -= 1
                    if p == 0:
                        break
                j -= 1
            name = toks[j - 1] if j > 0 else ""
            k = i
            while k < n and not (toks[k] == "}" and depth[k] == 0):
                k += 1
            if re.fullmatch(r"[A-Za-z_]\w*", name) and \
                    (j < 2 or toks[j - 2] != "="):
                out.setdefault(name, []).append((i, k, toks[j + 1:i - 1]))
            i = k
        i += 1
    return out, depth


def _param_names(param_toks):
    """Parameter names in order: the `NAME` of `( * NAME )`, else the last
    identifier of each top-level comma-separated declaration. Name-based, so a
    function-pointer parameter declared through a typedef
    (`scpi_command_callback_t body`) is found too (#896 comment (j))."""
    out, cur, d = [], [], 0
    for t in list(param_toks) + [","]:
        if t in "([":
            d += 1
        elif t in ")]":
            d -= 1
        if t == "," and d == 0:
            s = " ".join(cur)
            m = re.search(r"\( \* (?:const )?([A-Za-z_]\w*) \)", s)
            ids = [x for x in cur if re.fullmatch(r"[A-Za-z_]\w*", x)]
            out.append(m.group(1) if m else (ids[-1] if ids else ""))
            cur = []
        else:
            cur.append(t)
    return out


def _called_params(body_toks, params):
    """Parameters the body CALLS: `p (` or `( * p ) (`."""
    s = " ".join(body_toks)
    return [p for p in params[1:] if p and re.search(
        r"(?:(?<![\w.>])%s|\( \* %s \)) \(" % (p, p), s)]


# A PLAIN argument: a name, a literal or a number. Names are further checked
# against the macro map (plain_name), so one cannot expand into work.
_THIN_ARG = r"(?:[A-Za-z_]\w*|__LIT__|-?[0-9][\w.]*)"
_PLAIN_ARGS = r"%s(?: , %s)*" % (_THIN_ARG, _THIN_ARG)
# Everything ahead of the take, and the refusal arm, runs WITHOUT the claim,
# so both are held to plain arguments. Free text there let a getter's
# argument -- or a second declarator, `* q = (p->X = 10, p)` -- change the
# configuration before a BUSY refusal (codex r3, PR #1450).
_C_KEYWORDS = ("goto", "return", "break", "continue", "if", "else", "while",
               "for", "do", "switch", "case", "default", "sizeof")
# `goto work ;` has the shape `T NAME ;`, so a keyword is barred as the type
# (codex r6, PR #1450: a goto jumped over the take into the dispatch).
_DECL = (r"(?:const )?(?!(?:%s) )[A-Za-z_]\w*(?: const)?" % "|".join(_C_KEYWORDS) +
         r"(?: \*(?: const)?)* [A-Za-z_]\w*"
         r"(?: = (?:%s) \( %s \))? ; " % ("|".join(_PREFIX_GETTERS), _PLAIN_ARGS))
CLAIM_REJECT = "SCPI_RejectCfgClaim"
_ARM_ARG = r"%s(?: == %s)?" % (_THIN_ARG, _THIN_ARG)
_ARM = (r"return (?:%s \( %s(?: , %s)* \)|%s) ; "
        % (CLAIM_REJECT, _ARM_ARG, _ARM_ARG, _THIN_ARG))
_TAKE_STORED = (r"StreamingCfgClaim (?P<v>[A-Za-z_]\w*) = %s \( \) ; "
                r"if \( (?P=v) != %s \) \{ %s\} "
                % (CLAIM_BEGIN, CLAIM_OK, _ARM))
_TAKE_INLINE = (r"if \( %s \( \) != %s \) \{ %s\} "
                % (CLAIM_BEGIN, CLAIM_OK, _ARM))
_SHAPE = re.compile(
    r"^\{ (?P<pre>(?:%s)*)(?P<take>%s|%s)(?P<body>.*[;}] )%s \( \) ; "
    r"return (?P<ret>[A-Za-z_]\w*) ; \}$"
    % (_DECL, _TAKE_STORED, _TAKE_INLINE, CLAIM_END))
# BODY must end on `;` or `}`, so the release STARTS a statement. Without
# that, `if (r == SCPI_RES_OK) Streaming_EndConfigChange();` -- a release on
# the success path only, which leaks the claim on every error -- matched,
# with the `if ( ... )` absorbed into BODY (codex r1, PR #1450).
_DISPATCH = re.compile(
    r"^(?:[A-Za-z_]\w* )?[A-Za-z_]\w* = (?P<callee>[A-Za-z_]\w*) "
    r"\( (?P<args>[^;{}]*)\) ; $")
# A thin caller is ONE call whose arguments are plain names, literals or
# numbers: nothing runs before the callee takes the claim. `[^;{}]*` let
# `return CalSaveCommon(...), SetPrecision(context);` -- a comma expression
# whose second operand changes configuration with no claim -- count as one
# claimed call (codex r2, PR #1450).
_THIN = re.compile(r"^\{ return (?P<t>[A-Za-z_]\w*) \( (?P<args>%s(?: , %s)*) \) ; \}$"
                   % (_THIN_ARG, _THIN_ARG))


_DEFINE = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)(\([^)]*\))?(.*)$", re.S)
_EXITS = ("return", "goto", "longjmp", "setjmp")


def macro_map(sources):
    """{name: [replacement token lists]} for every `#define` in `sources`
    ({path: text}). Every definition is kept: under `#if` variants a name can
    have several, and fail-closed means the worst one counts."""
    out = {}
    for src in sources.values():
        for m in _PREPROC.finditer(strip_c_comments(src)):
            d = _DEFINE.match(m.group(0).replace("\\\n", " "))
            if d:
                out.setdefault(d.group(1), []).append(
                    _TOKEN.findall(_blank(d.group(3))))
    return out


def exit_macros(macros):
    """Macro names whose expansion can leave a function or touch the claim:
    a replacement naming return/goto/longjmp/setjmp, Begin/End, or another
    such macro (to a fixpoint). `RETURN_IF_ERROR(r)` invoked between the take
    and the release left with the claim held while every token check passed,
    because the `return` is in the macro, not the body (codex r2, PR #1450)."""
    bad = {n for n, reps in macros.items()
           if any(set(r) & (set(_EXITS) | {CLAIM_BEGIN, CLAIM_END}) for r in reps)}
    grew = True
    while grew:
        grew = False
        for n, reps in macros.items():
            if n not in bad and any(set(r) & bad for r in reps):
                bad.add(n)
                grew = True
    return bad


_ASSIGN_OPS = {"=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",
               "<<=", ">>=", "++", "--"}


def plain_name(name, macros, _seen=None):
    """False if `name` is a macro whose expansion -- followed through every
    macro it names, to any depth -- contains a call, an assignment or an
    increment. One level was not enough: `#define K K_IMPL` with the work in
    K_IMPL passed (codex r3, PR #1450). Every definition counts."""
    seen = set() if _seen is None else _seen
    if name in seen or name not in macros:
        return True
    seen.add(name)
    for r in macros[name]:
        for i, tk in enumerate(r):
            if tk in _ASSIGN_OPS:
                return False
            # A call is `(` after a name, `)` or `]`: `f(x)`, `(f)(x)`,
            # `(*fp)(x)`, `t[i](x)`. Only the first shape was caught, so
            # `#define K (SetX)()` passed (codex r4, PR #1450). A cast
            # applied to a parenthesised value reads the same and is refused
            # too: fail closed.
            if tk == "(" and i > 0 and (r[i - 1] in (")", "]") or
                                       re.fullmatch(r"[A-Za-z_]\w*", r[i - 1])):
                return False
            if re.fullmatch(r"[A-Za-z_]\w*", tk):
                if not plain_name(tk, macros, seen):
                    return False
    return True


def _names(text):
    return [t for t in text.split() if re.fullmatch(r"[A-Za-z_]\w*", t)]


def wrapper_shape(body_toks, exits=frozenset(), macros=None):
    """-> (None, dispatched_callee_or_None) when `body_toks` (a function body,
    braces included) has the recognised shape, else (reason, None)."""
    if "__PP__" in body_toks:
        return ("has a preprocessor directive inside it, so which take, "
                "release or exit is compiled cannot be read from the source"), None
    hidden = sorted(set(body_toks) & set(exits))
    if hidden:
        return ("uses %s, a macro whose expansion can return, jump, or take "
                "or release the claim, so the shape seen is not the code "
                "compiled" % "/".join(hidden)), None
    # Exactly one take and one release in the WHOLE function. The shape bars
    # them from BODY, but the rejection arm's expression is free text, and
    # `return (Streaming_EndConfigChange(), SCPI_RES_ERR);` there released
    # ANOTHER transport's claim on every BUSY refusal (codex r2, PR #1450).
    if body_toks.count(CLAIM_BEGIN) != 1 or body_toks.count(CLAIM_END) != 1:
        return ("names %s %d time(s) and %s %d time(s); a claim-taker has "
                "exactly one of each" % (CLAIM_BEGIN, body_toks.count(CLAIM_BEGIN),
                                         CLAIM_END, body_toks.count(CLAIM_END))), None
    s = " ".join(body_toks)
    m = _SHAPE.match(s)
    if not m:
        return ("does not have the recognised claim shape (take with its "
                "verdict branched on and refused, a body that cannot leave, "
                "one release, then `return <var>;`)"), None
    if macros:
        # The final `return NAME;` runs AFTER the release, so it is held to
        # the same rule: `#define RESULT (cfg->X = 10, result)` did work
        # after the claim was given back (codex r4, PR #1450).
        hid = sorted({n for n in _names(" ".join((m.group("pre"), m.group("take"),
                                                   m.group("ret"))))
                      if not plain_name(n, macros)})
        if hid:
            return ("ahead of the take, in its refusal arm or in the final "
                    "return uses %s, a macro that expands to a call or an "
                    "assignment, so work runs without the claim"
                    % "/".join(hid)), None
    body = m.group("body")
    bad = sorted(set(body.split()) & _BODY_FORBIDDEN)
    if bad:
        return ("has %s between the take and the release, so a path can "
                "leave holding the claim or skip it" % "/".join(bad)), None
    d = _DISPATCH.match(body)
    return None, (d.group("callee") if d else None)


def read_list(path, needs_reason=True):
    """Reviewed-list file -> {key: reason}. `#` starts a comment line. A line
    is `KEY` or `KEY -- reason`; with needs_reason a missing reason is an
    error, because an unexplained exemption is the silent pass the list
    exists to make loud."""
    out, errors = {}, []
    if not os.path.isfile(path):
        return out, ["%s not found" % path]
    with open(path, encoding="utf-8") as fh:
        for n, line in enumerate(fh, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            key, _, reason = line.partition(" -- ")
            key, reason = key.strip(), reason.strip()
            if needs_reason and not reason:
                errors.append("%s:%d: %r has no ` -- reason`" % (path, n, key))
            if key in out:
                errors.append("%s:%d: %r listed twice" % (path, n, key))
            out[key] = reason
    return out, errors


def check_claims(scpi_files, other_files, table_text, claimed, reviewed,
                 macros=None):
    """#896 -> (problems, summary). Pure, so --self-test can drive it.

    scpi_files / other_files: {path: source} for services/SCPI/*.c|h and for
    every other firmware source read for (a)/(b); table_text: the file holding
    the command table; claimed: {pattern: reason}; reviewed: {function: reason}.
    """
    problems = []
    if macros is None:
        macros = macro_map(dict(scpi_files, **other_files))
    exits = exit_macros(macros)
    toks = {p: tokens(s) for p, s in scpi_files.items()}
    funcs, depths = {}, {}
    for p, t in toks.items():
        fs, depth = functions(t)
        depths[p] = depth
        for name, defs in fs.items():
            for (o, c, params) in defs:
                funcs.setdefault(name, []).append((p, o, c, params))

    # (a) nothing outside services/SCPI takes or releases the claim. A
    # declaration (the prototypes in streaming.h) is not a call.
    other_toks = {p: tokens(s) for p, s in other_files.items()}

    def _named(t, name):
        return [i for i, tk in enumerate(t)
                if tk == name and not _is_signature(t, i)]

    for p, t in sorted(other_toks.items()):
        # streaming.c defines the primitives, and their definitions are
        # signatures; it gets no further exemption. Skipping the whole file
        # hid any OTHER function there taking the claim (codex r1 blind leg,
        # PR #1450: `(void)Streaming_BeginConfigChange();` in
        # Streaming_ClearStats passed every check).
        if _named(t, CLAIM_BEGIN) or _named(t, CLAIM_END):
            problems.append(
                "%s calls %s()/%s() outside %s, which this check reads; a "
                "claim taken there is not examined at all (#896). Move it, or "
                "widen SCPI_DIR. (%s only DEFINES them.)"
                % (p, CLAIM_BEGIN, CLAIM_END, SCPI_DIR, CLAIM_PRIMITIVE_FILE))

    # (a) continued: the claim taken through a macro, or named outside any
    # function in services/SCPI (an initializer taking its address), would
    # be invisible to the per-function shapes below -- refused.
    claim_pp = re.compile(r"\b(?:%s|%s)\b" % (CLAIM_BEGIN, CLAIM_END))
    for p, src in sorted(list(scpi_files.items()) + list(other_files.items())):
        for m in _PREPROC.finditer(strip_c_comments(src)):
            if claim_pp.search(_blank(m.group(0))):
                problems.append(
                    "%s: a preprocessor line names %s/%s. A claim taken "
                    "through a macro is invisible to the shape check, so it "
                    "is refused (#896)." % (p, CLAIM_BEGIN, CLAIM_END))
                break
    for p, t in sorted(toks.items()):
        inside = set()
        for defs in funcs.values():
            for (q, o, c, _) in defs:
                if q == p:
                    inside.update(range(o, c + 1))
        for name in (CLAIM_BEGIN, CLAIM_END):
            for i in _named(t, name):
                if i not in inside:
                    problems.append(
                        "%s: %s is named outside any function (an "
                        "initializer or a table), where the shape check "
                        "cannot see it (#896)." % (p, name))

    # Shapes.
    takers, dispatched, fnptr_helpers = {}, {}, {}
    for name, defs in sorted(funcs.items()):
        for (p, o, c, params) in defs:
            body = toks[p][o:c + 1]
            if CLAIM_BEGIN not in body and CLAIM_END not in body:
                continue
            takers[name] = p
            if name in reviewed:
                continue
            why, callee = wrapper_shape(body, exits, macros)
            if why:
                problems.append(
                    "%s: %s() %s. If it is correct, list it in %s with the "
                    "reason it is safe (#896)." % (p, name, why, REVIEWED_LIST))
                continue
            pnames = _param_names(params)
            called = _called_params(body, pnames)
            if called and (callee is None or callee not in called):
                problems.append(
                    "%s: %s() calls its parameter %s() in a form the shape "
                    "check does not recognise, so what runs under the claim "
                    "cannot be pinned (#896 comment (i)). Write the dispatch "
                    "as `result = %s(context);`, or review it in %s."
                    % (p, name, called[0], called[0], REVIEWED_LIST))
                continue
            if callee is None:
                continue                    # an inline body; nothing to pin
            if callee in called:
                fnptr_helpers[name] = pnames.index(callee) - 1
            else:
                dispatched.setdefault(callee, []).append(name)

    # (b) for a function-pointer helper, what it dispatches is the argument at
    # that position in every call.
    for helper, idx in sorted(fnptr_helpers.items()):
        for p, t in toks.items():
            for i, tk in enumerate(t):
                if tk != helper or i + 1 >= len(t) or t[i + 1] != "(" or \
                        (i > 0 and t[i - 1] in ("*",)):
                    continue
                # split the argument list at depth 1
                args, cur, d, j = [], [], 0, i + 1
                while j < len(t):
                    if t[j] in "([{":
                        d += 1
                        if d == 1:
                            j += 1
                            continue
                    elif t[j] in ")]}":
                        d -= 1
                        if d == 0:
                            args.append(cur)
                            break
                    if t[j] == "," and d == 1:
                        args.append(cur)
                        cur = []
                    else:
                        cur.append(t[j])
                    j += 1
                if j >= len(t) or _is_signature(t, i):
                    continue
                pos = idx + 1           # idx counts from after the context
                if len(args) <= pos or len(args[pos]) != 1 or \
                        not re.fullmatch(r"[A-Za-z_]\w*", args[pos][0]):
                    problems.append(
                        "%s: a call to %s() passes something other than a "
                        "plain function name as the body it dispatches, so "
                        "what runs under the claim cannot be pinned (#896)."
                        % (p, helper))
                    continue
                dispatched.setdefault(args[pos][0], []).append(helper)

    for name in sorted(dispatched):
        if name not in funcs:
            problems.append(
                "%s() is dispatched under the claim by %s but is not defined "
                "in %s, so who else can call it cannot be checked (#896)."
                % (name, ", ".join(sorted(set(dispatched[name]))), SCPI_DIR))
            continue
        uses = []
        for p, t in toks.items():
            depth = depths[p]
            for i, tk in enumerate(t):
                if tk == name and not (depth[i] == 0 and _is_signature(t, i)):
                    uses.append(p)      # anything but a definition/prototype
        for p, t in other_toks.items():
            uses += [p + " (outside %s)" % SCPI_DIR] * len(_named(t, name))
        if len(uses) != 1:
            problems.append(
                "%s() is meant to run only under the claim taken by %s, but "
                "it is named %d time(s) outside its definition and "
                "prototypes (%s). A second caller, or a command table row "
                "naming it, runs it with no claim held (#896)."
                % (name, ", ".join(sorted(set(dispatched[name]))), len(uses),
                   ", ".join(sorted(set(uses)))))

    # One definition each. Two (an `#if`/`#else` pair, an `#if 0` twin) and
    # the shape that was checked may not be the one compiled (#901's "dead
    # preprocessor twin").
    for name in sorted(set(takers) | set(dispatched)):
        if len(funcs.get(name, [])) > 1:
            problems.append(
                "%s() is defined %d times in %s (preprocessor branches?), so "
                "the definition checked may not be the one compiled (#896)."
                % (name, len(funcs[name]), SCPI_DIR))

    # A preprocessor line naming a claim-taker, a helper or a body that runs
    # under the claim is an ALIAS the token census cannot count: `#define B
    # XClaimed` then `.callback = B` registers a second, unclaimed route to
    # the body with every check green (codex r1, PR #1450). Refused.
    # Every `*Claimed` function too, whatever its caller's shape: a wrapper
    # that grew a statement dropped its callee from `dispatched`, and a macro
    # alias of it then passed (codex r6, PR #1450).
    pinned = (set(takers) | set(dispatched) | set(fnptr_helpers) |
              {n for n in funcs if n.endswith("Claimed")})
    if pinned:
        pin_pp = re.compile(r"\b(?:%s)\b" % "|".join(sorted(pinned)))
        for p, src in sorted(list(scpi_files.items()) + list(other_files.items())):
            for m in _PREPROC.finditer(strip_c_comments(src)):
                hit = pin_pp.search(_blank(m.group(0)))
                if hit:
                    problems.append(
                        "%s: a preprocessor line names %s(), which the claim "
                        "pins. A macro alias is a route the census cannot "
                        "count, so it is refused (#896)." % (p, hit.group(0)))

    # Every `*Claimed` function is meant to run only under a claim, whatever
    # shape its caller has. A wrapper that grew one extra statement became an
    # inline body, and its callee silently stopped being pinned -- a table
    # row could then name it directly (codex r5, PR #1450). So by name: one
    # use, inside a function that takes a claim (this one, or the
    # session-start claim of #977), or as an argument of a one-call wrapper
    # around such a function.
    starts = {CLAIM_BEGIN, SESSION_BEGIN}
    claim_fns = {n for n, defs in funcs.items()
                 if any(set(toks[p][o:c + 1]) & starts for (p, o, c, _) in defs)}
    for name in sorted(n for n in funcs if n.endswith("Claimed") and n not in claim_fns):
        uses = [(p, i) for p, t in toks.items() for i, tk in enumerate(t)
                if tk == name and not _is_signature(t, i)]
        ok = len(uses) == 1
        if ok:
            p, i = uses[0]
            encl = [(n, o, c) for n, defs in funcs.items()
                    for (q, o, c, _) in defs if q == p and o < i < c]
            ok = bool(encl)
            if ok:
                n, o, c = encl[0]
                thin = _THIN.match(" ".join(toks[p][o:c + 1]))
                ok = n in claim_fns or bool(thin and thin.group("t") in claim_fns)
        if not ok:
            problems.append(
                "%s() is named as running under a claim but is used %d "
                "time(s), not once from a claim-taker or a one-call wrapper "
                "around one, so it can run without the claim (#896)."
                % (name, len(uses)))

    # (c) the claim-holding commands are the reviewed set.
    regs, unparsed = parse_registrations(strip_c_comments(table_text))
    if unparsed or not regs:
        problems.append("the command table could not be read (%d unreadable "
                        "row(s), %d read), so the claim-holding commands "
                        "cannot be listed (#896)." % (unparsed, len(regs)))
    holders = set(takers)
    for name, defs in funcs.items():
        for (p, o, c, _) in defs:
            m = _THIN.match(" ".join(toks[p][o:c + 1]))
            # An argument that is a macro expanding to a call runs before the
            # callee takes the claim, so it is not plain.
            if m and not all(plain_name(a, macros)
                             for a in _names(m.group("args"))):
                m = None
            if m and m.group("t") in takers and m.group("t") not in reviewed:
                if len(defs) > 1:
                    problems.append(
                        "%s() is defined %d times in %s, so whether the "
                        "compiled one takes the claim cannot be read (#896)."
                        % (name, len(defs), SCPI_DIR))
                holders.add(name)
    holding = {pat for pat, cb in regs if cb in holders}
    # libscpi dispatches to the FIRST row that accepts a spelling
    # (findCommandHeader, parser.c). A row earlier in the table that accepts
    # any spelling of a claim-holding pattern takes those commands away from
    # it, while the set above still counts the pattern as held (codex r2,
    # PR #1450: a getter registered first under CONFigure:VOLTage:PRECision).
    for i, (pat, cb) in enumerate(regs):
        if cb not in holders:
            continue
        nodes = pat.rstrip("?").split(":")
        q = "?" if pat.endswith("?") else ""
        spellings = {":".join(c) + q for c in itertools.product(
            *[(n, _short_form(n) or n) for n in nodes])}
        for earlier, ecb in regs[:i]:
            if ecb != cb and any(is_form_of(sp, earlier) for sp in spellings):
                problems.append(
                    "%s (%s()) is shadowed by the earlier row %s (%s()), which "
                    "libscpi matches first, so the claim-holding callback is "
                    "not what runs (#896)." % (pat, cb, earlier, ecb))
                break
    for pat in sorted(holding - set(claimed)):
        problems.append(
            "%s holds the config-change claim but is not in %s. If that is "
            "intended, add it (#896)." % (pat, CLAIMED_LIST))
    callbacks = dict(regs)
    for pat in sorted(set(claimed) - holding):
        problems.append(
            "%s is listed in %s but its callback %s() no longer takes the "
            "config-change claim, so it can change the configuration while a "
            "session arms or runs (#896)."
            % (pat, CLAIMED_LIST, callbacks.get(pat, "<unregistered>")))

    # (d) no stale review.
    for name in sorted(set(reviewed) - set(takers)):
        problems.append("%s lists %s(), which no longer takes the claim (or "
                        "no longer exists): remove the entry (#896)."
                        % (REVIEWED_LIST, name))

    summary = ("%d claim-taking function(s) in %s (%d reviewed), %d "
               "function(s) reachable only under a claim, %d command(s) "
               "holding it" % (len(takers), SCPI_DIR,
                               len(set(reviewed) & set(takers)),
                               len(dispatched), len(holding)))
    return problems, summary


def _brace_depth(t, i):
    """Brace depth at t[i], not counting a brace opened by `extern "C" {`."""
    d, stack = 0, []
    for j in range(i):
        if t[j] == "{":
            linkage = j >= 2 and t[j - 2] == "extern" and t[j - 1] == "__LIT__"
            stack.append(linkage)
            d += 0 if linkage else 1
        elif t[j] == "}" and stack:
            d -= 0 if stack.pop() else 1
    return d


def _is_signature(t, i):
    """True iff the NAME at t[i] is a file-scope declarator -- a definition
    or a prototype: preceded by a type-ish token (identifier or `*`) and
    followed by a parenthesised list that ends in `{` or `;`."""
    if i == 0 or not (re.fullmatch(r"[A-Za-z_]\w*", t[i - 1]) or t[i - 1] == "*"):
        return False
    # Only at FILE scope (or inside an `extern "C" { }` block). Inside a
    # function every mention is an expression: `1 * Begin()` read as the
    # declarator `* Begin()` and hid a claim taken in streaming.c (codex
    # r6, PR #1450).
    if _brace_depth(t, i) != 0:
        return False
    if i + 1 >= len(t) or t[i + 1] != "(":
        return False
    d, j = 0, i + 1
    while j < len(t):
        if t[j] == "(":
            d += 1
        elif t[j] == ")":
            d -= 1
            if d == 0:
                break
        j += 1
    return j + 1 < len(t) and t[j + 1] in ("{", ";")


def read_sources(root):
    """-> (scpi_files, other_files) under `root`."""
    scpi, other = {}, {}
    base = os.path.join(root, FIRMWARE_SRC)
    for d, dirs, files in os.walk(base):
        rel = os.path.relpath(d, root).replace(os.sep, "/")
        dirs[:] = [x for x in dirs if x not in _SKIP_DIRS]
        for f in files:
            if not f.endswith((".c", ".h")):
                continue
            p = rel + "/" + f
            with open(os.path.join(d, f), encoding="utf-8",
                      errors="replace") as fh:
                src = fh.read()
            (scpi if rel == SCPI_DIR else other)[p] = src
    return scpi, other


def read_all_sources(root):
    """Every .c/.h under FIRMWARE_SRC, vendored directories INCLUDED -- for
    the macro map only: a macro a SCPI file uses may be defined in one."""
    out = {}
    for d, _, files in os.walk(os.path.join(root, FIRMWARE_SRC)):
        for f in files:
            if f.endswith((".c", ".h")):
                with open(os.path.join(d, f), encoding="utf-8",
                          errors="replace") as fh:
                    out[os.path.join(d, f)] = fh.read()
    return out


_CHECKS = []


def _ck(name, got, want):
    ok = got == want
    _CHECKS.append(ok)
    if not ok:
        print("  self-test FAIL: %s: got %r want %r" % (name, got, want))


_CL_ADC = '''
static scpi_result_t RangeClaimed(scpi_t * context);
static scpi_result_t RangeClaimed(scpi_t * context) {
    return SCPI_RES_OK;
}
scpi_result_t SCPI_Range(scpi_t * context) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY,
                                   "CONF:ADC:RANGe");
    }
    scpi_result_t result = RangeClaimed(context);
    Streaming_EndConfigChange();
    return result;
}
static scpi_result_t CalSaveCommon(scpi_t * context, int type) {
    AInRuntimeArray * p = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY, "x");
    }
    bool saved = Save(type, p);
    if (saved) { Refresh(); }
    scpi_result_t result = saved ? SCPI_RES_OK : SCPI_RES_ERR;
    Streaming_EndConfigChange();
    return result;
}
scpi_result_t SCPI_CalSave(scpi_t * context) {
    return CalSaveCommon(context, 1);
}
'''
_CL_IF = '''
static scpi_result_t SCPI_MemRunClaimed(scpi_t * context,
                                        scpi_result_t (*body)(scpi_t *),
                                        const char *what) {
    StreamingCfgClaim claim = Streaming_BeginConfigChange();
    if (claim != STREAM_CFG_CLAIM_OK) {
        return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY, what);
    }
    scpi_result_t result = body(context);
    Streaming_EndConfigChange();
    return result;
}
static scpi_result_t SCPI_MemResetClaimed(scpi_t * context) {
    return SCPI_RES_OK;
}
static scpi_result_t SCPI_MemReset(scpi_t * context) {
    return SCPI_MemRunClaimed(context, SCPI_MemResetClaimed, "SYSTem:MEMory:RESet");
}
static scpi_result_t SCPI_Idn(scpi_t * context) { return SCPI_RES_OK; }
static const scpi_command_t scpi_commands[] = {
    {.pattern = "*IDN?", .callback = SCPI_Idn,},
    {.pattern = "CONFigure:ADC:RANGe", .callback = SCPI_Range,},
    {.pattern = "CONFigure:ADC:SAVEcal", .callback = SCPI_CalSave,},
    {.pattern = "SYSTem:MEMory:RESet", .callback = SCPI_MemReset,},
    SCPI_CMD_LIST_END
};
'''
_CL_OTHER = '''
StreamingCfgClaim Streaming_BeginConfigChange(void);
void Streaming_EndConfigChange(void);
'''
_CL_CLAIMED = {"CONFigure:ADC:RANGe": "", "CONFigure:ADC:SAVEcal": "",
               "SYSTem:MEMory:RESet": ""}


def _claims(adc=None, iface=None, other=None, claimed=None, reviewed=None):
    """check_claims over the fixture, with any part replaced."""
    scpi = {SCPI_DIR + "/SCPIADC.c": _CL_ADC if adc is None else adc,
            SCPI_DIR + "/SCPIInterface.c": _CL_IF if iface is None else iface}
    oth = {"firmware/src/services/streaming.h":
           _CL_OTHER if other is None else other}
    return check_claims(scpi, oth, scpi[SCPI_DIR + "/SCPIInterface.c"],
                        _CL_CLAIMED if claimed is None else claimed,
                        reviewed or {})[0]


def _red(probs, text):
    return any(text in p for p in probs)


def self_test_claims():
    """#896. One refusal per rule, the shapes each rule must still allow,
    PR #901's mutation fixtures re-aimed at a command wrapper, and the two
    mutation proofs #896 asks for, run against the real tree in memory."""
    _ck("#896: the fixture is clean", _claims(), [])

    # -- what the shape must still accept -----------------------------------
    take = ("    StreamingCfgClaim claim = Streaming_BeginConfigChange();\n"
            "    if (claim != STREAM_CFG_CLAIM_OK) {\n"
            "        return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY,\n"
            "                                   \"CONF:ADC:RANGe\");\n    }\n")
    assert take in _CL_ADC
    inline = _CL_ADC.replace(take,
        "    if (Streaming_BeginConfigChange() != STREAM_CFG_CLAIM_OK) {\n"
        "        return SCPI_RES_ERR;\n    }\n")
    _ck("#896: the inline verdict test is a recognised take", _claims(inline), [])
    own_line = _CL_ADC.replace("scpi_result_t SCPI_Range(scpi_t * context) {",
                               "scpi_result_t\nSCPI_Range(scpi_t * context)\n{")
    _ck("#896: layout does not matter (#901: a return type on its own line)",
        _claims(own_line), [])
    lit = _CL_ADC.replace('"CONF:ADC:RANGe"',
                          '"Streaming_EndConfigChange(); return x;"')
    _ck("#896: a literal spelling a call is not one (#901 _blank arm)",
        _claims(lit), [])
    _ck("#896: a prototype in a header is not a claim taken outside SCPI",
        _claims(other=_CL_OTHER), [])

    # -- #901's mutations, re-aimed at a command wrapper: every one red -----
    def mut(o, n):
        assert o in _CL_ADC, o
        return _CL_ADC.replace(o, n, 1)
    begin = "    StreamingCfgClaim claim = Streaming_BeginConfigChange();\n"
    arm = ("    if (claim != STREAM_CFG_CLAIM_OK) {\n"
           "        return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY,\n"
           "                                   \"CONF:ADC:RANGe\");\n    }\n")
    disp = ("    scpi_result_t result = RangeClaimed(context);\n"
            "    Streaming_EndConfigChange();\n")
    for label, src in (
            ("the verdict discarded with (void)",
             mut(begin + arm, "    (void)Streaming_BeginConfigChange();\n")),
            ("a bare discarded call", mut(begin + arm,
                                          "    Streaming_BeginConfigChange();\n")),
            ("a non-void cast", mut(begin + arm,
                                    "    (int)Streaming_BeginConfigChange();\n")),
            ("a labelled call", mut(begin + arm,
                                    "    retry: Streaming_BeginConfigChange();\n")),
            ("a case-labelled call", mut(begin + arm,
                                         "    case 1: Streaming_BeginConfigChange();\n")),
            ("a for-init clause", mut(begin + arm,
                                      "    for (Streaming_BeginConfigChange(); 0; ) { }\n")),
            ("a comma operator", mut(begin + arm,
                                     "    x = (Streaming_BeginConfigChange(), 0);\n")),
            ("the verdict stored and never read", mut(arm, "")),
            ("`(void)claim;` in place of the arm", mut(arm, "    (void)claim;\n")),
            ("the verdict handed to a log call", mut(begin + arm,
             "    StreamingCfgClaim claim;\n"
             "    log_claim(claim = Streaming_BeginConfigChange());\n")),
            ("the arm testing the wrong value",
             mut("claim != STREAM_CFG_CLAIM_OK", "claim == STREAM_CFG_CLAIM_OK")),
            ("the claim gutted", mut("= Streaming_BeginConfigChange();",
                                     "= STREAM_CFG_CLAIM_OK;")),
            ("the dispatch after the release (#864)",
             mut(disp, "    Streaming_EndConfigChange();\n"
                       "    scpi_result_t result = RangeClaimed(context);\n")),
            ("the release before the take", mut(begin, "    Streaming_EndConfigChange();\n" + begin)),
            ("two claim pairs", mut(disp, disp + "    Streaming_BeginConfigChange();\n"
                                           "    Streaming_EndConfigChange();\n")),
            ("no release at all", mut("    Streaming_EndConfigChange();\n", "")),
            ("an early return inside the claim",
             mut(disp, "    if (busy) { return SCPI_RES_ERR; }\n" + disp)),
            ("a goto inside the claim", mut(disp, "    goto out;\n" + disp)),
            ("work moved ahead of the take",
             mut(begin, "    Refresh();\n" + begin)),
            ("work after the release", mut("    Streaming_EndConfigChange();\n    return result;\n}\nstatic scpi_result_t CalSaveCommon",
                                           "    Streaming_EndConfigChange();\n    Refresh();\n    return result;\n}\nstatic scpi_result_t CalSaveCommon")),
            ("an assignment the `if` tests (#901 condtest: correct C, unrecognised)",
             mut(begin + arm, "    StreamingCfgClaim claim;\n"
                 "    if ((claim = Streaming_BeginConfigChange()) != STREAM_CFG_CLAIM_OK) {\n"
                 "        return SCPI_RES_ERR;\n    }\n"))):
        _ck("#896 shape: %s is red" % label,
            any("SCPI_Range()" in p or "CalSaveCommon()" in p or
                "CONFigure:ADC:RANGe" in p for p in _claims(src)), True)
    cond = mut(begin + arm, "    StreamingCfgClaim claim;\n"
               "    if ((claim = Streaming_BeginConfigChange()) != STREAM_CFG_CLAIM_OK) {\n"
               "        return SCPI_RES_ERR;\n    }\n")
    _ck("#896: ...and a REVIEWED unrecognised shape passes",
        _claims(cond, reviewed={"SCPI_Range": "reviewed"}), [])
    _ck("#896: an early return in an INLINE body is red too",
        _red(_claims(_CL_ADC.replace("    if (saved) { Refresh(); }\n",
                                     "    if (!saved) { return SCPI_RES_ERR; }\n")),
             "CalSaveCommon() has return"), True)

    # -- (a) where the claim is taken ---------------------------------------
    _ck("#896 (a): a claim taken outside services/SCPI is red",
        _red(_claims(other=_CL_OTHER + "void f(void) { Streaming_BeginConfigChange(); }\n"),
             "outside firmware/src/services/SCPI"), True)
    _ck("#896 (a): a claim taken through a macro is red",
        _red(_claims(_CL_ADC + "#define TAKE() Streaming_BeginConfigChange()\n"),
             "preprocessor line names"), True)
    _ck("#896 (a): the claim named in a file-scope initializer is red",
        _red(_claims(_CL_ADC + "static void *gP = (void *)Streaming_BeginConfigChange;\n"),
             "named outside any function"), True)

    # -- (b) what runs under the claim is reachable only through it ---------
    _ck("#896 (b): a second caller of a claimed body is red",
        _red(_claims(_CL_ADC + "void g(scpi_t * c) { RangeClaimed(c); }\n"),
             "RangeClaimed() is meant to run only under the claim"), True)
    off = _CL_IF.replace(".callback = SCPI_Range,", ".callback = RangeClaimed,")
    probs = _claims(iface=off)
    _ck("#896 (b): a table row naming the claimed body directly is red",
        _red(probs, "RangeClaimed() is meant to run only under the claim"), True)
    _ck("#896 (b): ...and the row is reported as no longer holding the claim",
        _red(probs, "CONFigure:ADC:RANGe is listed"), True)
    _ck("#896 (b): a helper's body called elsewhere is red",
        _red(_claims(iface=_CL_IF + "void h(scpi_t * c) { SCPI_MemResetClaimed(c); }\n"),
             "SCPI_MemResetClaimed() is meant to run only under the claim"), True)
    _ck("#896 (b): a helper handed a non-name body is red",
        _red(_claims(iface=_CL_IF.replace("SCPI_MemRunClaimed(context, SCPI_MemResetClaimed,",
                                          "SCPI_MemRunClaimed(context, gTable[0],")),
             "something other than a plain function name"), True)
    _ck("#896 (b): a dispatched body defined nowhere is red",
        _red(_claims(_CL_ADC.replace(
            "static scpi_result_t RangeClaimed(scpi_t * context) {\n    return SCPI_RES_OK;\n}\n", "")),
            "is not defined"), True)

    # -- (c) the claim-holding commands are the reviewed set ----------------
    unwrapped = _CL_ADC.replace(begin + arm, "").replace(
        "    Streaming_EndConfigChange();\n    return result;\n}\nstatic scpi_result_t CalSaveCommon",
        "    return result;\n}\nstatic scpi_result_t CalSaveCommon")
    _ck("#896 (c): a wrapper with its claim removed is red, by command",
        _red(_claims(unwrapped), "CONFigure:ADC:RANGe is listed in"), True)
    _ck("#896 (c): a thin caller doing work first no longer counts",
        _red(_claims(_CL_ADC.replace("    return CalSaveCommon(context, 1);",
                                     "    Refresh();\n    return CalSaveCommon(context, 1);")),
             "CONFigure:ADC:SAVEcal is listed in"), True)
    _ck("#896 (c): an unlisted claim-holding command is red",
        _red(_claims(claimed={"CONFigure:ADC:RANGe": "",
                              "SYSTem:MEMory:RESet": ""}),
             "CONFigure:ADC:SAVEcal holds the config-change claim but is not in"), True)
    _ck("#896 (c): an unreadable table is red",
        _red(_claims(iface=_CL_IF.replace(".callback = SCPI_Idn,", ".callback = ,")),
             "command table could not be read"), True)

    # -- preprocessor, twins, dispatch forms, positional rows ----------------
    _ck("#896: a conditional inside a claim-taking body is red",
        _red(_claims(mut(disp, "#ifdef X\n" + disp + "#endif\n")),
             "preprocessor directive inside it"), True)
    twin = _CL_ADC + ("#if 0\nscpi_result_t SCPI_CalSave(scpi_t * context) {\n"
                      "    return CalSaveCommon(context, 2);\n}\n#endif\n")
    _ck("#896: a second definition (an #if twin) of a holder is red",
        _red(_claims(twin), "defined 2 times"), True)
    _ck("#896: a second definition of a taker is red",
        _red(_claims(_CL_ADC + "#if 0\n" + _CL_ADC.split(
            "static scpi_result_t CalSaveCommon")[0].split(
            "scpi_result_t SCPI_Range")[1].join(["scpi_result_t SCPI_Range", ""])
            + "#endif\n"), "SCPI_Range() is defined 2 times"), True)
    deref = _CL_IF.replace("scpi_result_t result = body(context);",
                           "scpi_result_t result = (*body)(context);")
    _ck("#896: an explicit-dereference dispatch is red, not unpinned (#896 (i))",
        _red(_claims(iface=deref), "calls its parameter body()"), True)
    tdef = _CL_IF.replace("scpi_result_t (*body)(scpi_t *),",
                          "scpi_command_callback_t body,")
    _ck("#896: a typedef'd dispatch parameter is still a helper (#896 (j))",
        _claims(iface=tdef), [])
    _ck("#896: ...and its body is still pinned to it",
        _red(_claims(iface=tdef + "void h(scpi_t * c) { SCPI_MemResetClaimed(c); }\n"),
             "SCPI_MemResetClaimed() is meant to run only under the claim"), True)
    pos = _CL_IF.replace('{.pattern = "*IDN?", .callback = SCPI_Idn,},',
                         '{"SYSTem:MEMory:FOO", SCPI_Idn},')
    _ck("#896: a positional table row is unreadable, not skipped (#896 (m))",
        _red(_claims(iface=pos), "1 unreadable row(s)"), True)
    _ck("#896: ...but a string array elsewhere is not a row",
        _claims(iface=_CL_IF + 'static const char *k[] = {"a", "b"};\n'), [])

    # -- codex r1 (PR #1450): each scenario as the audit wrote it ------------
    for label, guard in (("an un-braced success-only `if`", "if (result == SCPI_RES_OK) "),
                         ("an `else`", "if (x) { y(); } else "),
                         ("a `while`", "while (0) ")):
        src = _CL_ADC.replace(disp, disp.replace(
            "    Streaming_EndConfigChange();", "    " + guard + "Streaming_EndConfigChange();"))
        _ck("#896 r1: a release behind %s is red" % label,
            _red(_claims(src), "SCPI_Range()"), True)
    braced = _CL_ADC.replace(disp, disp.replace(
        "    Streaming_EndConfigChange();",
        "    if (result != SCPI_RES_OK) { Note(); }\n    Streaming_EndConfigChange();"))
    _ck("#896 r1: ...but a braced `if` BEFORE an unconditional release passes",
        _claims(braced), [])
    alias = _CL_IF.replace("static const scpi_command_t",
                           "#define RANGE_BODY RangeClaimed\nstatic const scpi_command_t").replace(
        '    {.pattern = "*IDN?", .callback = SCPI_Idn,},',
        '    {.pattern = "*IDN?", .callback = SCPI_Idn,},\n'
        '    {.pattern = "CONFigure:ADC:RAW", .callback = RANGE_BODY,},')
    _ck("#896 r1: a macro alias of a claimed body is red",
        _red(_claims(iface=alias), "names RangeClaimed()"), True)
    _ck("#896 r1: a macro alias of a helper is red",
        _red(_claims(iface="#define RUN SCPI_MemRunClaimed\n" + _CL_IF),
             "names SCPI_MemRunClaimed()"), True)
    for label, row in (("split across adjacent literals",
                        '{"CONFigure:ADC:" "RAW", SCPI_Range},'),
                       ("spelled by a macro", '{PAT_RAW, SCPI_Range},')):
        _ck("#896 r1: a positional table row %s is unreadable" % label,
            _red(_claims(iface=_CL_IF.replace(
                '    {.pattern = "*IDN?", .callback = SCPI_Idn,},',
                '    {.pattern = "*IDN?", .callback = SCPI_Idn,},\n    ' + row)),
                "1 unreadable row(s)"), True)
    prim = ("StreamingCfgClaim Streaming_BeginConfigChange(void) {\n"
            "    return STREAM_CFG_CLAIM_OK;\n}\n"
            "void Streaming_EndConfigChange(void) {\n}\n")
    def _with_prim(extra):
        scpi = {SCPI_DIR + "/SCPIADC.c": _CL_ADC, SCPI_DIR + "/SCPIInterface.c": _CL_IF}
        oth = {"firmware/src/services/streaming.h": _CL_OTHER,
               CLAIM_PRIMITIVE_FILE: prim + extra}
        return check_claims(scpi, oth, _CL_IF, _CL_CLAIMED, {})[0]
    _ck("#896 r1: the primitives' own definitions are not callers",
        _with_prim(""), [])
    _ck("#896 r1: another function in streaming.c taking the claim is red",
        _red(_with_prim("void Streaming_ClearStats(void) {\n"
                        "    (void)Streaming_BeginConfigChange();\n}\n"),
             CLAIM_PRIMITIVE_FILE + " calls"), True)
    _ck("#896: `do Begin();` is a call, not a declaration",
        _red(_claims(other=_CL_OTHER + "void f(void) { do Streaming_BeginConfigChange(); while (0); }\n"),
             "outside firmware/src/services/SCPI"), True)

    # -- codex r2 (PR #1450) ---------------------------------------------------
    rif = "#define RETURN_IF_ERROR(r) do { if ((r) != SCPI_RES_OK) return (r); } while (0)\n"
    exit_src = rif + _CL_ADC.replace(disp, disp.replace(
        "    Streaming_EndConfigChange();", "    RETURN_IF_ERROR(result);\n    Streaming_EndConfigChange();"))
    _ck("#896 r2: an exit hidden in a macro is red",
        _red(_claims(exit_src), "uses RETURN_IF_ERROR"), True)
    _ck("#896 r2: ...through a second macro too",
        _red(_claims("#define CHECK(r) RETURN_IF_ERROR(r)\n" + exit_src.replace(
            "    RETURN_IF_ERROR(result);", "    CHECK(result);")), "uses CHECK"), True)
    _ck("#896 r2: a macro with no exit in it is not accused",
        _claims("#define CLAMP(x) ((x) > 3 ? 3 : (x))\n" + _CL_ADC.replace(
            "    if (saved) { Refresh(); }", "    if (saved) { Refresh(CLAMP(type)); }")), [])
    arm_end = _CL_ADC.replace(
        "return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY,\n"
        "                                   \"CONF:ADC:RANGe\");",
        "return (Streaming_EndConfigChange(), SCPI_RES_ERR);")
    _ck("#896 r2: a release inside the rejection arm is red",
        _red(_claims(arm_end), "Streaming_EndConfigChange 2 time(s)"), True)
    comma = _CL_ADC.replace("    return CalSaveCommon(context, 1);",
                            "    return CalSaveCommon(context, 1), Refresh();")
    _ck("#896 r2: a comma expression is not a thin caller",
        _red(_claims(comma), "CONFigure:ADC:SAVEcal is listed in"), True)
    _ck("#896 r2: a call as an argument is not a thin caller",
        _red(_claims(_CL_ADC.replace("    return CalSaveCommon(context, 1);",
                                     "    return CalSaveCommon(context, Refresh());")),
             "CONFigure:ADC:SAVEcal is listed in"), True)
    _ck("#896 r2: a macro argument expanding to a call is not a thin caller",
        _red(_claims("#define KIND Refresh()\n" + _CL_ADC.replace(
            "    return CalSaveCommon(context, 1);", "    return CalSaveCommon(context, KIND);")),
             "CONFigure:ADC:SAVEcal is listed in"), True)
    for label, row in (("the exact pattern", '"CONFigure:ADC:RANGe"'),
                       ("a short spelling", '"CONF:ADC:RANG"')):
        shadow = _CL_IF.replace(
            '    {.pattern = "*IDN?", .callback = SCPI_Idn,},',
            '    {.pattern = %s, .callback = SCPI_Idn,},\n'
            '    {.pattern = "*IDN?", .callback = SCPI_Idn,},' % row)
        _ck("#896 r2: an earlier row registering %s shadows the claim holder" % label,
            _red(_claims(iface=shadow), "CONFigure:ADC:RANGe (SCPI_Range()) is shadowed"), True)
    _ck("#896 r2: ...but a LATER duplicate does not",
        _claims(iface=_CL_IF.replace("    SCPI_CMD_LIST_END",
                '    {.pattern = "CONFigure:ADC:RANGe", .callback = SCPI_Idn,},\n'
                '    SCPI_CMD_LIST_END')), [])

    # -- codex r3 (PR #1450) ---------------------------------------------------
    getter = "    AInRuntimeArray * p = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS);\n"
    assert getter in _CL_ADC
    for label, new in (
            ("a second declarator doing work",
             "    AInRuntimeArray * p = BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_AIN_CHANNELS),"
             " * q = (p->x = 10, p);\n"),
            ("work in a getter's argument",
             "    AInRuntimeArray * p = BoardRunTimeConfig_Get((Refresh(), BOARDRUNTIMECONFIG_AIN_CHANNELS));\n"),
            ("an assignment in a getter's argument",
             "    AInRuntimeArray * p = BoardRunTimeConfig_Get(gX = 1);\n")):
        _ck("#896 r3: %s before the take is red" % label,
            _red(_claims(_CL_ADC.replace(getter, new)), "CalSaveCommon()"), True)
    _ck("#896 r3: a getter argument macro expanding to work is red",
        _red(_claims("#define AIN_IMPL (Refresh(), 3)\n#define AIN AIN_IMPL\n" +
                     _CL_ADC.replace("BOARDRUNTIMECONFIG_AIN_CHANNELS);", "AIN);")),
             "uses AIN"), True)
    _ck("#896 r3: a getter argument macro that only ASSIGNS is red",
        _red(_claims("#define AIN (gX = 3)\n" +
                     _CL_ADC.replace("BOARDRUNTIMECONFIG_AIN_CHANNELS);", "AIN);")),
             "uses AIN"), True)
    _ck("#896 r3: ...and one that increments",
        _red(_claims("#define AIN (gX++)\n" +
                     _CL_ADC.replace("BOARDRUNTIMECONFIG_AIN_CHANNELS);", "AIN);")),
             "uses AIN"), True)
    _ck("#896 r3: a plain getter-argument macro is not accused",
        _claims("#define AIN 3\n" + _CL_ADC.replace("BOARDRUNTIMECONFIG_AIN_CHANNELS);", "AIN);")), [])
    arm = ("return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY,\n"
           "                                   \"CONF:ADC:RANGe\");")
    assert arm in _CL_ADC
    for label, new in (("a call other than the reject helper", "return Refresh();"),
                       ("an assignment", "return SCPI_RejectCfgClaim(context, gX = 1, 0);"),
                       ("a macro doing work",
                        "return SCPI_RejectCfgClaim(context, claim == STREAM_CFG_CLAIM_BUSY, WHAT);")):
        pre = "#define WHAT (Refresh(), \"x\")\n" if "WHAT" in new else ""
        _ck("#896 r3: a refusal arm with %s is red" % label,
            _red(_claims(pre + _CL_ADC.replace(arm, new)), "SCPI_Range()"), True)
    _ck("#896 r3: a two-level macro argument in a thin caller is not thin",
        _red(_claims("#define KIND_IMPL (Refresh(), 1)\n#define KIND KIND_IMPL\n" +
                     _CL_ADC.replace("    return CalSaveCommon(context, 1);",
                                     "    return CalSaveCommon(context, KIND);")),
             "CONFigure:ADC:SAVEcal is listed in"), True)
    _ck("#896 r3: a self-referencing macro does not hang the check",
        _claims("#define KIND KIND\n" + _CL_ADC.replace(
            "    return CalSaveCommon(context, 1);", "    return CalSaveCommon(context, KIND);")), [])
    _ck("#896 r3: a row with two .callback fields is unreadable",
        _red(_claims(iface=_CL_IF.replace(
            '{.pattern = "CONFigure:ADC:RANGe", .callback = SCPI_Range,},',
            '{.pattern = "CONFigure:ADC:RANGe", .callback = SCPI_Range, .callback = SCPI_Idn,},')),
            "1 unreadable row(s)"), True)
    _ck("#896 r3: a callback that is not a bare name is unreadable",
        _red(_claims(iface=_CL_IF.replace(".callback = SCPI_Range,", ".callback = SCPI_Range + 0,")),
             "1 unreadable row(s)"), True)
    _ck("#896 r3: a macro used as a table entry is unreadable",
        _red(_claims(iface=_CL_IF.replace(
            '    {.pattern = "*IDN?", .callback = SCPI_Idn,},',
            '    EXTRA_ROW,\n    {.pattern = "*IDN?", .callback = SCPI_Idn,},')),
            "1 unreadable row(s)"), True)
    hook_row = '    {.pattern = "*IDN?", .callback = SCPI_Idn,},'
    _ck("#1486: a row behind a test-hook switch is read",
        _claims(iface=_CL_IF.replace(
            hook_row, "#if HOOK_X()\n" + hook_row + "\n#endif")), [])
    _ck("#1486: ...but any other directive in the table is unreadable",
        _red(_claims(iface=_CL_IF.replace(
            hook_row, "#if !HOOK_X()\n" + hook_row + "\n#endif")),
            "unreadable row(s)"), True)
    _ck("#896 r3: ...but SCPI_CMD_LIST_END NOT last is unreadable",
        _red(_claims(iface=_CL_IF.replace(
            '    {.pattern = "*IDN?", .callback = SCPI_Idn,},',
            '    SCPI_CMD_LIST_END,\n    {.pattern = "*IDN?", .callback = SCPI_Idn,},')),
            "unreadable row(s)"), True)

    # -- codex r4 (PR #1450) ---------------------------------------------------
    first_row = '    {.pattern = "*IDN?", .callback = SCPI_Idn,},'
    _ck("#896 r4: a NULL row ahead of other rows is unreadable",
        _red(_claims(iface=_CL_IF.replace(first_row,
             '    {.pattern = NULL, .callback = NULL},\n' + first_row)),
             "1 unreadable row(s)"), True)
    _ck("#896 r4: ...but a NULL row LAST is the sentinel",
        _claims(iface=_CL_IF.replace("    SCPI_CMD_LIST_END",
                "    {.pattern = NULL, .callback = SCPI_Idn,},")), [])
    _ck("#896 r4: a positional element after the designated fields is unreadable",
        _red(_claims(iface=_CL_IF.replace(
            '{.pattern = "CONFigure:ADC:RANGe", .callback = SCPI_Range,},',
            '{.callback = SCPI_Range, .pattern = "CONFigure:ADC:RANGe", SCPI_Idn},')),
            "1 unreadable row(s)"), True)
    _ck("#896 r4: ...a designated .tag is not positional",
        _claims(iface=_CL_IF.replace(
            '{.pattern = "CONFigure:ADC:RANGe", .callback = SCPI_Range,},',
            '{.pattern = "CONFigure:ADC:RANGe", .callback = SCPI_Range, .tag = 3,},')), [])
    ret = "    Streaming_EndConfigChange();\n    return result;\n}\nstatic scpi_result_t CalSaveCommon"
    assert ret in _CL_ADC
    _ck("#896 r4: a final return macro doing work after the release is red",
        _red(_claims("#define RESULT (gX = 10, result)\n" + _CL_ADC.replace(
            ret, ret.replace("return result;", "return RESULT;"))), "uses RESULT"), True)
    for label, defn in (("`(Fn)()`", "(SetKind)()"), ("`(*fp)()`", "(*gKindFn)()"),
                        ("`t[0]()`", "gKinds[0]()")):
        _ck("#896 r4: a thin argument macro calling through %s is not thin" % label,
            _red(_claims("#define KIND %s\n" % defn + _CL_ADC.replace(
                "    return CalSaveCommon(context, 1);",
                "    return CalSaveCommon(context, KIND);")),
                "CONFigure:ADC:SAVEcal is listed in"), True)
    _ck("#896 r4: a getter argument macro `(Fn)()` is red",
        _red(_claims("#define AIN (AinKey)()\n" +
                     _CL_ADC.replace("BOARDRUNTIMECONFIG_AIN_CHANNELS);", "AIN);")),
             "uses AIN"), True)

    # -- codex r5 (PR #1450) ---------------------------------------------------
    grown = _CL_ADC.replace(disp, disp.replace(
        "    Streaming_EndConfigChange();", "    (void)result;\n    Streaming_EndConfigChange();"))
    _ck("#896 r5: a wrapper grown an extra statement still passes on its own",
        _claims(grown), [])
    _ck("#896 r5: ...but its *Claimed body named by a table row is red",
        _red(_claims(grown, iface=_CL_IF.replace(
            '    {.pattern = "*IDN?", .callback = SCPI_Idn,},',
            '    {.pattern = "*IDN?", .callback = SCPI_Idn,},\n'
            '    {.pattern = "CONFigure:ADC:RANGe?", .callback = RangeClaimed,},')),
            "RangeClaimed() is named as running under a claim but is used 2"), True)
    _ck("#896 r5: a *Claimed function called from a non-claim function is red",
        _red(_claims(_CL_ADC + "static scpi_result_t FooClaimed(scpi_t * c) { return 0; }\n"
                     "void g(scpi_t * c) { FooClaimed(c); }\n"),
             "FooClaimed() is named as running under a claim"), True)
    sess = ("static scpi_result_t RunStartClaimed(scpi_t * c, scpi_result_t (*b)(scpi_t *)) {\n"
            "    if (Streaming_BeginSessionStart() != STREAM_START_CLAIM_OK) { return 0; }\n"
            "    scpi_result_t r = b(c);\n    Streaming_EndSessionStart();\n    return r;\n}\n"
            "static scpi_result_t GoClaimed(scpi_t * c) { return 0; }\n"
            "scpi_result_t SCPI_Go(scpi_t * c) { return RunStartClaimed(c, GoClaimed); }\n")
    _ck("#896 r5: a *Claimed body handed to a session-start helper is fine",
        _claims(_CL_ADC + sess), [])
    for label, row in (('a pattern expression', '"XCONFigure:ADC:RANGe" + 1'),
                       ('a pattern macro', 'RANGE_PATTERN')):
        _ck("#896 r5: %s is unreadable" % label,
            _red(_claims(iface=_CL_IF.replace(
                '    {.pattern = "*IDN?", .callback = SCPI_Idn,},',
                '    {.pattern = %s, .callback = SCPI_Idn,},\n'
                '    {.pattern = "*IDN?", .callback = SCPI_Idn,},' % row)),
                "1 unreadable row(s)"), True)
    _ck("#896 r5: a second command table is unreadable",
        _red(_claims(iface=_CL_IF + "static const scpi_command_t extra[] = {\n"
                     '    {.pattern = "CONFigure:ADC:RAW", .callback = SCPI_Range,},\n'
                     "    SCPI_CMD_LIST_END\n};\n"), "unreadable row(s)"), True)
    _ck("#896 r5: a command row outside the table is unreadable",
        _red(_claims(iface=_CL_IF + 'static const scpi_command_t one = '
                     '{.pattern = "CONFigure:ADC:RAW", .callback = SCPI_Range,};\n'),
             "1 unreadable row(s)"), True)

    # -- codex r6 (PR #1450) ---------------------------------------------------
    for label, stmt in (("`1 * Begin()`", "unsigned c = 1 * Streaming_BeginConfigChange();"),
                        ("`a * Begin()`", "a * Streaming_BeginConfigChange();"),
                        ("a local prototype-shaped statement",
                         "StreamingCfgClaim Streaming_BeginConfigChange(void);")):
        _ck("#896 r6: %s inside a streaming.c function is a call" % label,
            _red(_with_prim("void Streaming_ClearStats(void) {\n    %s\n}\n" % stmt),
                 CLAIM_PRIMITIVE_FILE + " calls"), True)
    _ck("#896 r6: a prototype inside `extern \"C\" { }` is still a declaration",
        _claims(other='extern "C" {\n' + _CL_OTHER + "}\n"), [])
    _ck("#896 r6: a macro alias of an un-pinned *Claimed body is red",
        _red(_claims(grown + "#define RANGE_BODY RangeClaimed\n"), "names RangeClaimed()"), True)
    _ck("#896 r6: a goto ahead of the take is red",
        _red(_claims(_CL_ADC.replace(begin, "    goto work;\n" + begin)), "SCPI_Range()"), True)
    _ck("#896 r6: no recognised command table is unreadable",
        _red(_claims(iface=_CL_IF.replace("static const scpi_command_t scpi_commands[] = {",
                                          "static const scpi_command_t *scpi_commands = "
                                          "(const scpi_command_t[]) {")),
             "unreadable row(s)"), True)

    # -- (d) no stale review --------------------------------------------------
    _ck("#896 (d): a reviewed entry that takes no claim is red",
        _red(_claims(reviewed={"SCPI_Idn": "x"}), "no longer takes the claim"), True)

    # -- the reviewed lists' format ------------------------------------------
    import tempfile
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False) as fh:
        fh.write("# c\nA -- fine\nB\nA -- twice\n")
    try:
        got, errs = read_list(fh.name)
        _ck("#896: a reviewed entry without a reason is an error",
            any("'B' has no" in e for e in errs), True)
        _ck("#896: a duplicate entry is an error",
            any("listed twice" in e for e in errs), True)
    finally:
        os.unlink(fh.name)

    # -- #896's mutation proofs, against the REAL tree -----------------------
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.normpath(os.path.join(here, "..", ".."))
    if not os.path.isdir(os.path.join(root, SCPI_DIR)):
        root = os.getcwd()          # a copy of this file run from the repo root
    if not os.path.isdir(os.path.join(root, SCPI_DIR)):
        _ck("#896: the real tree is readable for the mutation proofs", False, True)
        return
    scpi, other = read_sources(root)
    claimed, _ = read_list(os.path.join(root, CLAIMED_LIST), needs_reason=False)
    reviewed, _ = read_list(os.path.join(root, REVIEWED_LIST))
    adc_p, if_p = SCPI_DIR + "/SCPIADC.c", SCPI_DIR + "/SCPIInterface.c"

    def real(files):
        return check_claims(files, other, files[if_p], claimed, reviewed)[0]

    _ck("#896: the real tree is clean", real(scpi), [])
    for path, fn, claimed_body, pattern in (
            (adc_p, "SCPI_ADCChanRangeSet", "ADCChanRangeSetClaimed",
             "CONFigure:ADC:RANGe"),
            (if_p, "SCPI_SetDataPrecision", "SCPI_SetDataPrecisionClaimed",
             "CONFigure:VOLTage:PRECision")):
        src = scpi[path]
        m = re.search(r"(?m)^(?:static )?scpi_result_t %s\(scpi_t \* context\) "
                      r"\{\n(?:.*\n)*?\}\n" % fn, src)
        if not m:
            _ck("#896 proof: %s found to mutate" % fn, False, True)
            continue
        cut = dict(scpi)
        cut[path] = (src[:m.start()] + m.group(0).split("{", 1)[0] +
                     "{\n    return %s(context);\n}\n" % claimed_body +
                     src[m.end():])
        _ck("#896 proof: removing %s's claim wrapper reds, naming %s"
            % (fn, pattern), _red(real(cut), pattern + " is listed in"), True)

    # codex r2's real-tree scenarios (PR #1450).
    head = "static const scpi_command_t scpi_commands[] = {\n"
    flat_if = scpi[if_p].replace("\r\n", "\n")
    m = re.search(r"(?m)^(?:static )?scpi_result_t SCPI_ADCChanRangeSet\(scpi_t \* context\) "
                  r"\{\n(?:.*\n)*?\}\n", scpi[adc_p].replace("\r\n", "\n"))
    rng = m.group(0) if m else ""
    _ck("#896 r2 real tree: SCPI_ADCChanRangeSet is located",
        "    Streaming_EndConfigChange();\n" in rng, True)
    if rng:
        cut = dict(scpi)
        cut[adc_p] = ("#define RETURN_IF_ERROR(r) do { if ((r) != SCPI_RES_OK) return (r); } while (0)\n"
                      + scpi[adc_p].replace("\r\n", "\n").replace(rng, rng.replace(
                          "    Streaming_EndConfigChange();\n",
                          "    RETURN_IF_ERROR(result);\n    Streaming_EndConfigChange();\n")))
        _ck("#896 r2 real tree: RETURN_IF_ERROR before the release reds",
            _red(real(cut), "uses RETURN_IF_ERROR"), True)
    m = re.search(r"return SCPI_RejectCfgClaim\(context,\s*[^;]*;",
                  flat_if[flat_if.find("SCPI_SetDataPrecision(scpi_t * context) {"):])
    _ck("#896 r2 real tree: SCPI_SetDataPrecision's rejection arm is located", bool(m), True)
    if m:
        start = flat_if.find("SCPI_SetDataPrecision(scpi_t * context) {")
        cut = dict(scpi)
        cut[if_p] = (flat_if[:start] + flat_if[start:].replace(
            m.group(0), "return (Streaming_EndConfigChange(), SCPI_RES_ERR);", 1))
        _ck("#896 r2 real tree: a release in the rejection arm reds",
            _red(real(cut), "SCPI_SetDataPrecision()"), True)
    flat_adc = scpi[adc_p].replace("\r\n", "\n")
    m = re.search(r"(?m)^(    return CalSaveCommon\(context, DaqifiSettings_UserAInCalParams,\s*[^;]*\));",
                  flat_adc)
    _ck("#896 r2 real tree: SCPI_ADCCalSave's thin call is located", bool(m), True)
    if m:
        cut = dict(scpi)
        cut[adc_p] = flat_adc.replace(m.group(0), m.group(1) + ", SCPI_RES_OK;", 1)
        _ck("#896 r2 real tree: a comma expression in a thin caller reds",
            _red(real(cut), "CONFigure:ADC:SAVEcal is listed in"), True)
    cut = dict(scpi)
    cut[if_p] = flat_if.replace(head, head +
        '    {.pattern = "CONFigure:VOLTage:PRECision", .callback = SCPI_GetDataPrecision,},\n', 1)
    _ck("#896 r2 real tree: a shadowing row ahead of a claim holder reds",
        _red(real(cut), "CONFigure:VOLTage:PRECision (SCPI_SetDataPrecision()) is shadowed"), True)

    # The CLI's --scpi override reaches the sweep (codex r2): a candidate
    # SCPIInterface.c with SCPI_SetDataPrecision's wrapper removed must fail
    # even though the checkout itself is clean.
    import subprocess
    import tempfile
    m = re.search(r"(?m)^(?:static )?scpi_result_t SCPI_SetDataPrecision\(scpi_t \* context\) "
                  r"\{\n(?:.*\n)*?\}\n", flat_if)
    if m:
        cand = (flat_if[:m.start()] + m.group(0).split("{", 1)[0] +
                "{\n    return SCPI_SetDataPrecisionClaimed(context);\n}\n" + flat_if[m.end():])
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as fh:
            fh.write(cand)
        try:
            r = subprocess.run([sys.executable, os.path.abspath(__file__),
                                "--root", root, "--scpi", fh.name],
                               capture_output=True, text=True)
            _ck("#896 r2: --scpi with the wrapper removed fails the sweep",
                (r.returncode, "CONFigure:VOLTage:PRECision is listed in" in r.stdout),
                (1, True))
        finally:
            os.unlink(fh.name)

    # codex r3's real-tree scenarios (PR #1450).
    sp = flat_if.find("static scpi_result_t SCPI_SetDataPrecision(scpi_t * context) {\n")
    _ck("#896 r3 real tree: SCPI_SetDataPrecision's opening is located", sp >= 0, True)
    if sp >= 0:
        open_ = "static scpi_result_t SCPI_SetDataPrecision(scpi_t * context) {\n"
        for label, decl in (
                ("a second declarator",
                 "    StreamingRuntimeConfig * p = BoardRunTimeConfig_Get(BOARDRUNTIME_STREAMING_CONFIGURATION),"
                 " * q = (p->VoltagePrecision = 10, p);\n"),
                ("a getter argument doing work",
                 "    StreamingRuntimeConfig * q = BoardRunTimeConfig_Get("
                 "(gX = 10, BOARDRUNTIME_STREAMING_CONFIGURATION));\n")):
            cut = dict(scpi)
            cut[if_p] = flat_if[:sp] + open_ + decl + flat_if[sp + len(open_):]
            _ck("#896 r3 real tree: %s ahead of SCPI_SetDataPrecision's take reds" % label,
                _red(real(cut), "SCPI_SetDataPrecision()"), True)
    m = re.search(r"(?m)^(    return CalSaveCommon\(context, )DaqifiSettings_FactAInCalParams,",
                  flat_adc)
    _ck("#896 r3 real tree: SCPI_ADCCalFSave's thin call is located", bool(m), True)
    if m:
        cut = dict(scpi)
        cut[adc_p] = ("#define FACTORY_KIND_IMPL (Refresh(), DaqifiSettings_FactAInCalParams)\n"
                      "#define FACTORY_KIND FACTORY_KIND_IMPL\n" +
                      flat_adc.replace(m.group(0), m.group(1) + "FACTORY_KIND,", 1))
        _ck("#896 r3 real tree: a two-level macro argument reds SAVEFcal",
            _red(real(cut), "CONFigure:ADC:SAVEFcal is listed in"), True)
    for label, row in (
            ("a duplicate .callback",
             '{.pattern = "CONFigure:VOLTage:PRECision", .callback = SCPI_SetDataPrecision,'
             ' .callback = SCPI_GetDataPrecision,},'),
            ("a macro entry ahead of it", "EXTRA_PRECISION_ROW,")):
        cut = dict(scpi)
        cut[if_p] = flat_if.replace(head, head + "    " + row + "\n", 1)
        _ck("#896 r3 real tree: %s in the table reds" % label,
            _red(real(cut), "unreadable row(s)"), True)

    # codex r4's real-tree scenarios (PR #1450).
    for label, edit, want in (
            ("an early NULL row",
             lambda f: f.replace(head, head + "    {.pattern = NULL, .callback = NULL},\n", 1),
             "unreadable row(s)"),
            ("a positional element overriding PRECision's callback",
             # The row may carry a `.tag` (#1442's SCPI_MAXP): match it with or
             # without one, so the scenario does not go inert when a tag is added.
             lambda f: re.sub(
                 r'\{\.pattern = "CONFigure:VOLTage:PRECision", '
                 r'\.callback = SCPI_SetDataPrecision,(?: \.tag = [^}]*)?\}',
                 '{.callback = SCPI_SetDataPrecision, .pattern = "CONFigure:VOLTage:PRECision",'
                 ' SCPI_GetDataPrecision}', f, count=1),
             "unreadable row(s)")):
        cut = dict(scpi)
        cut[if_p] = edit(flat_if)
        _ck("#896 r4 real tree: the edit for %s applied" % label, cut[if_p] != flat_if, True)
        _ck("#896 r4 real tree: %s reds" % label, _red(real(cut), want), True)
    if sp >= 0:
        fn = flat_if[sp:flat_if.find("\n}\n", sp) + 3]
        cut = dict(scpi)
        cut[if_p] = ("#define PRECISION_RESULT (gX = 10, result)\n" +
                     flat_if.replace(fn, fn.replace("    return result;\n",
                                                    "    return PRECISION_RESULT;\n"), 1))
        _ck("#896 r4 real tree: a final-return macro in SCPI_SetDataPrecision reds",
            _red(real(cut), "uses PRECISION_RESULT"), True)
    if m:
        cut = dict(scpi)
        cut[adc_p] = ("#define FACTORY_KIND (FactoryKind)()\n" +
                      flat_adc.replace(m.group(0), m.group(1) + "FACTORY_KIND,", 1))
        _ck("#896 r4 real tree: a `(Fn)()` macro argument reds SAVEFcal",
            _red(real(cut), "CONFigure:ADC:SAVEFcal is listed in"), True)

    # codex r5's real-tree scenarios (PR #1450).
    if sp >= 0:
        fn = flat_if[sp:flat_if.find("\n}\n", sp) + 3]
        grown = fn.replace("    Streaming_EndConfigChange();\n",
                           "    (void)result;\n    Streaming_EndConfigChange();\n")
        q_row = re.search(r'\{\.pattern = "CONFigure:VOLTage:PRECision\?", '
                          r'\.callback = (SCPI_GetDataPrecision),', flat_if)
        _ck("#896 r5 real tree: the PRECision? row is located", bool(q_row), True)
        if q_row:
            cut = dict(scpi)
            body = flat_if.replace(fn, grown, 1)
            cut[if_p] = body.replace(q_row.group(0), q_row.group(0).replace(
                q_row.group(1), "SCPI_SetDataPrecisionClaimed"), 1)
            _ck("#896 r5 real tree: PRECision? re-pointed at the claimed body reds",
                _red(real(cut), "SCPI_SetDataPrecisionClaimed() is named as running"), True)
    cut = dict(scpi)
    cut[if_p] = flat_if.replace(head, head +
        '    {.pattern = "XCONFigure:VOLTage:PRECision" + 1, .callback = SCPI_GetDataPrecision,},\n', 1)
    _ck("#896 r5 real tree: a pattern expression ahead of PRECision reds",
        _red(real(cut), "unreadable row(s)"), True)
    prow = re.search(r'    \{\.pattern = "CONFigure:VOLTage:PRECision", [^\n]*\n', flat_if)
    if prow:
        cut = dict(scpi)
        cut[if_p] = (flat_if.replace(prow.group(0), "", 1) +
                     "static const scpi_command_t extra_commands[] = {\n" + prow.group(0) +
                     "    SCPI_CMD_LIST_END\n};\n")
        _ck("#896 r5 real tree: PRECision moved to a second table reds",
            _red(real(cut), "unreadable row(s)"), True)

    # codex r6's real-tree scenarios (PR #1450).
    st_src = other.get(CLAIM_PRIMITIVE_FILE, "").replace("\r\n", "\n")
    mm = re.search(r"(?m)^void Streaming_ClearStats\(void\) \{\n", st_src)
    _ck("#896 r6 real tree: Streaming_ClearStats is located", bool(mm), True)
    if mm:
        oth = dict(other)
        oth[CLAIM_PRIMITIVE_FILE] = (st_src[:mm.end()] +
            "    unsigned c = 1 * Streaming_BeginConfigChange(); (void)c;\n" + st_src[mm.end():])
        _ck("#896 r6 real tree: `1 * Begin()` in Streaming_ClearStats reds",
            _red(check_claims(scpi, oth, scpi[if_p], claimed, reviewed)[0],
                 CLAIM_PRIMITIVE_FILE + " calls"), True)
    if sp >= 0 and q_row:
        cut = dict(scpi)
        fn6 = flat_if[sp:flat_if.find("\n}\n", sp) + 3]
        body = flat_if.replace(fn6, fn6.replace("    Streaming_EndConfigChange();\n",
                               "    (void)result;\n    Streaming_EndConfigChange();\n"), 1)
        cut[if_p] = "#define PRECISION_BODY SCPI_SetDataPrecisionClaimed\n" + body.replace(
            q_row.group(0), q_row.group(0).replace(q_row.group(1), "PRECISION_BODY"), 1)
        _ck("#896 r6 real tree: an alias of the grown wrapper's body reds",
            _red(real(cut), "names SCPI_SetDataPrecisionClaimed()"), True)
        fn6g = fn6.replace("    StreamingCfgClaim claim", "    goto work;\n    StreamingCfgClaim claim", 1)
        cut = dict(scpi)
        cut[if_p] = flat_if.replace(fn6, fn6g, 1)
        _ck("#896 r6 real tree: a goto ahead of SCPI_SetDataPrecision's take reds",
            fn6g != fn6 and _red(real(cut), "SCPI_SetDataPrecision()"), True)
    cut = dict(scpi)
    cut[if_p] = flat_if.replace(head, "static const scpi_command_t *scpi_commands = "
                                "(const scpi_command_t[]) {\n", 1)
    _ck("#896 r6 real tree: a compound-literal table reds",
        cut[if_p] != flat_if and _red(real(cut), "unreadable row(s)"), True)

    # codex r1's real-tree scenarios (PR #1450), each must red.
    src = scpi[if_p]
    m = re.search(r"(?m)^(?:static )?scpi_result_t SCPI_SetDataPrecision\(scpi_t \* context\) "
                  r"\{\n(?:.*\n)*?\}\n", src.replace("\r\n", "\n"))
    body = m.group(0) if m else ""
    _ck("#896 r1 real tree: SCPI_SetDataPrecision is located",
        "    Streaming_EndConfigChange();\n" in body, True)
    if body:
        cond = body.replace("    Streaming_EndConfigChange();\n",
                            "    if (result == SCPI_RES_OK) Streaming_EndConfigChange();\n")
        cut = dict(scpi)
        cut[if_p] = src.replace("\r\n", "\n").replace(body, cond)
        _ck("#896 r1 real tree: a success-only release in SCPI_SetDataPrecision reds",
            _red(real(cut), "SCPI_SetDataPrecision()"), True)
    flat = src.replace("\r\n", "\n")
    _ck("#896 r1 real tree: the command table is located", head in flat, True)
    for label, add, want in (
            ("a macro alias of SCPI_SetDataPrecisionClaimed",
             ("#define PRECISION_BODY SCPI_SetDataPrecisionClaimed\n" + head +
              '    {.pattern = "CONFigure:VOLTage:RAW", .callback = PRECISION_BODY,},\n'),
             "names SCPI_SetDataPrecisionClaimed()"),
            ("a concatenated positional row",
             head + '    {"CONFigure:VOLTage:" "RAW", SCPI_SetDataPrecision},\n',
             "1 unreadable row(s)")):
        cut = dict(scpi)
        cut[if_p] = flat.replace(head, add, 1)
        _ck("#896 r1 real tree: %s reds" % label, _red(real(cut), want), True)


def self_test():
    # Floor lowered so the two-setter fixture is a valid sample.
    global KNOWN_MEM_SETTERS
    saved, KNOWN_MEM_SETTERS = KNOWN_MEM_SETTERS, 2
    try:
        probs, n = check(_GOOD)
        _ck("a compliant table is clean", probs, [])
        _ck("queries are not counted as setters", n, 2)

        # A brace inside a string literal must not truncate the body scan.
        _ck("literal braces do not unbalance the scan",
            CLAIM_HELPER in function_body(_GOOD, "SCPI_SetMemSdBuf"), True)

        # A CALL in a condition must not be mistaken for a definition. Without
        # the line anchor the signature regex backtracks across the inner `)`
        # and matches `if (helper_probe(x)) {`, returning that block as the
        # function body -- which would then be searched for the claim call.
        called = _GOOD + """
static scpi_result_t decoy(scpi_t * c) {
    if (helper_probe(c)) { return SCPI_RES_ERR; }
    return SCPI_RES_OK;
}
"""
        _ck("a call inside a condition is not read as a definition",
            function_body(called, "helper_probe"), None)

        # (1) one command routed off the helper
        off = _GOOD.replace(
            'return SCPI_MemRunClaimed(context, SCPI_SetMemWifiBufClaimed, "x");',
            'return SCPI_SetMemWifiBufClaimed(context);')
        probs, _ = check(off)
        _ck("a setter routed off the helper is caught",
            any("does not go through" in p for p in probs), True)

        # (2) the helper gutted -- every setter still routes through it
        gutted = _GOOD.replace(
            "StreamingCfgClaim claim = Streaming_BeginConfigChange();",
            "StreamingCfgClaim claim = STREAM_CFG_CLAIM_OK;")
        probs, _ = check(gutted)
        _ck("a gutted helper is caught (routing alone proves nothing)",
            any(CLAIM_BEGIN in p for p in probs), True)
        _ck("...and the gutted case is NOT reported as a routing problem",
            any("does not go through" in p for p in probs), False)

        # --- pre-merge audit on PR #863: two ways this reported a false OK ---

        # (1) reversed designated-initializer order. Legal C, and the old
        # parser required .pattern to be immediately followed by .callback, so
        # a setter written this way was never examined -- while the summary
        # line still claimed to have checked them all.
        rev = _GOOD.replace(
            '{.pattern = "SYSTem:MEMory:WIFI:BUFfer", .callback = SCPI_SetMemWifiBuf,},',
            '{.callback = SCPI_SetMemFoo, .pattern = "SYSTem:MEMory:FOO",},'
        ).replace(
            'static scpi_result_t SCPI_SetMemWifiBuf(scpi_t * context) {\n'
            '    return SCPI_MemRunClaimed(context, SCPI_SetMemWifiBufClaimed, "x");\n}',
            'static scpi_result_t SCPI_SetMemFoo(scpi_t * context) {\n'
            '    return SCPI_SetMemFooClaimed(context);\n}')
        probs, n = check(rev)
        _ck("a reversed-order registration is still examined", n, 2)
        _ck("...and an unclaimed one is caught",
            any("SYSTem:MEMory:FOO" in p for p in probs), True)

        # (2) a body that only MENTIONS the helper must not count as calling it.
        mention = _GOOD.replace(
            'return SCPI_MemRunClaimed(context, SCPI_SetMemSdBufClaimed, "a{b}c");',
            'const char *marker = "SCPI_MemRunClaimed"; (void)marker;\n'
            '    return SCPI_SetMemSdBufClaimed(context);')
        probs, _ = check(mention)
        _ck("a string mention is not accepted as a call",
            any("does not go through" in p for p in probs), True)

        # (3) an ABBREVIATED registration is a legal command and must be
        # examined. libscpi accepts each node full or truncated at its first
        # lowercase letter, independently, so `SYSTem:MEMory:` has four legal
        # spellings; matching only the full one meant an abbreviated setter was
        # never checked while the summary claimed otherwise.
        _ck("SYSTem spells full and short", _node_spellings("SYSTem"),
            ("SYSTem", "SYST"))
        _ck("an all-caps node has exactly ONE spelling",
            _node_spellings("APPLY"), ("APPLY",))
        _ck("all four prefix spellings are accepted", set(MEM_PREFIXES),
            {"SYSTem:MEMory:", "SYST:MEMory:", "SYSTem:MEM:", "SYST:MEM:"})

        abbrev = _GOOD.replace(
            '{.pattern = "SYSTem:MEMory:WIFI:BUFfer", .callback = SCPI_SetMemWifiBuf,},',
            '{.pattern = "SYST:MEM:FOO", .callback = SCPI_SetMemFoo,},'
        ).replace(
            'static scpi_result_t SCPI_SetMemWifiBuf(scpi_t * context) {\n'
            '    return SCPI_MemRunClaimed(context, SCPI_SetMemWifiBufClaimed, "x");\n}',
            'static scpi_result_t SCPI_SetMemFoo(scpi_t * context) {\n'
            '    return SCPI_SetMemFooClaimed(context);\n}')
        probs, n = check(abbrev)
        _ck("an abbreviated registration is still examined", n, 2)
        _ck("...and an unclaimed abbreviated setter is caught",
            any("SYST:MEM:FOO" in p for p in probs), True)

        # queries are still excluded whichever spelling they use
        _ck("an abbreviated QUERY is not counted as a setter",
            mem_setters([("SYST:MEM:FREE?", "SCPI_GetMemFree")]), [])

        # a row with a .pattern it cannot read is REPORTED, not skipped
        bad_row = _GOOD.replace(
            '{.pattern = "SYSTem:MEMory:SD:BUFfer", .callback = SCPI_SetMemSdBuf,},',
            '{.pattern = "SYSTem:MEMory:SD:BUFfer", .callback = ,},')
        probs, _ = check(bad_row)
        _ck("an unreadable table row fails rather than being skipped",
            any("could not read" in p for p in probs), True)

        # a commented-out registration must not be counted
        commented = _GOOD.replace(
            '    {.pattern = "SYSTem:MEMory:SD:BUFfer", .callback = SCPI_SetMemSdBuf,},',
            '//  {.pattern = "SYSTem:MEMory:SD:BUFfer", .callback = SCPI_SetMemSdBuf,},')
        _, n2 = check(commented)
        _ck("a commented-out registration is not counted", n2, 1)

        # ---- #864(2): the claim must be HELD ACROSS the dispatch ---------
        # Presence of Begin and End is what the checks above establish, and a
        # helper rewritten take -> release -> dispatch satisfies every one of
        # them while holding the claim across nothing.
        reordered = _GOOD.replace(
            "    scpi_result_t r = b(c);\n    Streaming_EndConfigChange();",
            "    Streaming_EndConfigChange();\n    scpi_result_t r = b(c);")
        assert reordered != _GOOD
        probs, _ = check(reordered)
        _ck("a dispatch AFTER the release is caught",
            any("outside the claim" in p for p in probs), True)

        nodispatch = _GOOD.replace("    scpi_result_t r = b(c);",
                                   "    scpi_result_t r = SCPI_RES_OK;")
        probs, _ = check(nodispatch)
        _ck("a helper that claims around no work at all is caught",
            any("no work at all" in p for p in probs), True)

        # ...and the property is UNVERIFIABLE rather than satisfied when the
        # dispatch target cannot be located. Refusing is the point: a silent
        # skip here is exactly the false OK this file exists to prevent.
        noparam = nodispatch.replace(
            "scpi_result_t (*b)(scpi_t *),\n", "")
        probs, _ = check(noparam)
        _ck("an unlocatable dispatch is refused, not skipped",
            any("UNVERIFIED" in p for p in probs), True)

        # a rename must be FOLLOWED, not reported
        renamed = _GOOD.replace("(*b)(scpi_t *)", "(*run)(scpi_t *)").replace(
            "scpi_result_t r = b(c);", "scpi_result_t r = run(c);")
        probs, _ = check(renamed)
        _ck("renaming the dispatch parameter is followed, not flagged",
            probs, [])

        # ...and the released-before-taken shape gets its own message, so the
        # log says which way round it went rather than only that it is wrong.
        swapped = _GOOD.replace(
            "    StreamingCfgClaim claim = Streaming_BeginConfigChange();",
            "    Streaming_EndConfigChange();").replace(
            "    Streaming_EndConfigChange();\n    return r;",
            "    StreamingCfgClaim claim = Streaming_BeginConfigChange();\n    return r;")
        assert swapped != _GOOD
        probs, _ = check(swapped)
        _ck("a claim released before it is taken is named as such",
            any("released before it is taken" in p for p in probs), True)

        # Round 1 of PR #894's review, found independently by the codex leg
        # and by Qodo /agentic_review: "between the FIRST Begin and the LAST
        # End" is not "inside a claim" -- the gap between two claim pairs
        # satisfies it while holding nothing.
        twopair = _GOOD.replace(
            "    scpi_result_t r = b(c);\n    Streaming_EndConfigChange();\n    return r;",
            "    Streaming_EndConfigChange();\n"
            "    scpi_result_t r = b(c);\n"
            "    claim = Streaming_BeginConfigChange();\n"
            "    Streaming_EndConfigChange();\n    return r;")
        assert twopair != _GOOD
        probs, _ = check(twopair)
        _ck("a dispatch between two claim pairs is refused, not passed",
            any("2 Streaming_BeginConfigChange() and 2 "
                "Streaming_EndConfigChange()" in p for p in probs), True)
        # Round 4: the counts are built at the call site, so the arm above
        # passes a gutted _ONE_REGION template. Round 2 rewrote that template
        # BECAUSE it was false and removed the only assertion on its wording
        # in the same edit -- the "a fix becomes the next finding" shape.
        _ck("...and the refusal says WHY, not just the counts",
            any("Positional containment is only decidable" in p
                for p in probs), True)

        # Round 2 (opus hunter): CALLING Begin is not USING it. A helper that
        # throws the verdict away refuses nothing, and `(void)` on an
        # otherwise-unused result is an ordinary way to silence a warning.
        discarded = _GOOD.replace(
            "    StreamingCfgClaim claim = Streaming_BeginConfigChange();\n"
            "    if (claim != STREAM_CFG_CLAIM_OK) { return SCPI_RejectCfgClaim(c, 1, what); }",
            "    (void)Streaming_BeginConfigChange();")
        assert discarded != _GOOD
        probs, _ = check(discarded)
        _ck("a helper that DISCARDS the claim verdict is caught",
            any("discards the result" in p for p in probs), True)
        # Round 3 (Qodo): STORING the verdict is not INSPECTING it. Delete
        # only the rejection arm and the assignment remains, so round 2's
        # check still passed while the helper dispatched after a BUSY verdict.
        stored = _GOOD.replace(
            "    if (claim != STREAM_CFG_CLAIM_OK) { return SCPI_RejectCfgClaim(c, 1, what); }\n",
            "")
        assert stored != _GOOD
        probs, _ = check(stored)
        _ck("a verdict stored but never read is caught",
            any("never inspects the verdict" in p for p in probs), True)

        # Round 4 (opus verifier): a "read" whose own prefix throws the value
        # away is not an inspection -- and this check's OWN message used to
        # advertise catching `(void)claim;`, which it did not.
        voided = stored.replace(
            "    scpi_result_t r = b(c);",
            "    (void)claim;\n    scpi_result_t r = b(c);")
        assert voided != stored
        _ck("`(void)claim;` is not an inspection",
            any("never inspects the verdict" in p for p in check(voided)[0]), True)
        for label, mutated in (
                ("a non-void cast still discards",
                 _GOOD.replace("StreamingCfgClaim claim = Streaming_BeginConfigChange();",
                               "(int)Streaming_BeginConfigChange();")),
                ("a labelled statement still discards",
                 _GOOD.replace("StreamingCfgClaim claim = Streaming_BeginConfigChange();",
                               "retry: Streaming_BeginConfigChange();")),
                ("a for-init clause still discards",
                 _GOOD.replace("StreamingCfgClaim claim = Streaming_BeginConfigChange();",
                               "for (Streaming_BeginConfigChange(); 0; ) { }"))):
            assert mutated != _GOOD, label
            _ck(label, any("discards the result" in p
                           for p in check(mutated)[0]), True)

        inline = _GOOD.replace(
            "    StreamingCfgClaim claim = Streaming_BeginConfigChange();\n"
            "    if (claim != STREAM_CFG_CLAIM_OK) {",
            "    if (Streaming_BeginConfigChange() != STREAM_CFG_CLAIM_OK) {")
        assert inline != _GOOD
        _ck("...and a helper that tests it inline is not accused",
            check(inline)[0], [])

        # ---- #864(1) residual: the claim PRIMITIVE, in streaming.c --------
        sprobs, sflag = check_streaming(_GOOD_STREAM)
        _ck("a compliant claim primitive is clean", sprobs, [])
        _ck("the flag is discovered from the reader, not hard-coded",
            sflag, "gCfgChangeBusy")
        # The declarator anchor in `claim_flag`. Deciding it needs a reader
        # that MENTIONS the initialiser's token: candidates come from the
        # READER's identifiers, and `_GOOD_STREAM`'s reader never says
        # `false`, so it is never offered there and the anchor never runs on
        # it. Written against `_GOOD_STREAM` this arm computed
        # `check_streaming(_GOOD_STREAM)[1]` a second time -- dominated by the
        # arm above it, and green with the anchor loosened to `[\w\s\*=]`
        # (#899). This variant's reader mentions `false`, so
        # `gSomethingElse`'s initialiser is a candidate the anchor must reject:
        # loosening the anchor makes `claim_flag` see TWO flags and refuse.
        init_reader = _GOOD_STREAM.replace(
            "    return (gCfgChangeBusy != 0u);",
            "    if (gCfgChangeBusy == 0u) { return false; }\n"
            "    return true;")
        assert init_reader != _GOOD_STREAM
        _ck("an initialiser is not mistaken for a declarator",
            claim_flag(strip_c_comments(init_reader)),
            ("gCfgChangeBusy", None))
        _ck("...and that reader is otherwise a compliant primitive",
            check_streaming(init_reader)[0], [])

        # THE case the CI trigger existed for and could not detect: a Begin
        # that hands out STREAM_CFG_CLAIM_OK without taking anything. Every
        # SCPI-side check still passes on it.
        _ck("a Begin that never sets the flag is caught",
            any("never sets" in p for p in
                check_streaming(_GOOD_STREAM.replace(
                    "        gCfgChangeBusy = 1u;\n", ""))[0]), True)
        _ck("a Begin that only COMPARES the flag is not credited with a write",
            any("never sets" in p for p in
                check_streaming(_GOOD_STREAM.replace(
                    "        gCfgChangeBusy = 1u;",
                    "        (void)(gCfgChangeBusy == 1u);"))[0]), True)
        _ck("an End that never clears the flag is caught",
            any("never clears" in p for p in
                check_streaming(_GOOD_STREAM.replace(
                    "    gCfgChangeBusy = 0u;\n}", "}"))[0]), True)

        # The test-and-set is a read-modify-write, not atomic on PIC32MZ.
        outside = _GOOD_STREAM.replace(
            "    taskENTER_CRITICAL();",
            "    gCfgChangeBusy = 1u;\n    taskENTER_CRITICAL();").replace(
            "        gCfgChangeBusy = 1u;\n        result = STREAM_CFG_CLAIM_OK;",
            "        result = STREAM_CFG_CLAIM_OK;")
        assert outside != _GOOD_STREAM
        _ck("a set outside the critical section is caught",
            any("outside its critical section" in p
                for p in check_streaming(outside)[0]), True)
        _ck("...and a set with no critical section at all is caught",
            any("read-modify-write" in p for p in check_streaming(
                outside.replace("    taskENTER_CRITICAL();\n", "").replace(
                    "    taskEXIT_CRITICAL();\n", ""))[0]), True)

        # Same round-1 class on the streaming side, and its twin: a set
        # between two disjoint critical sections is inside neither.
        split_cs = _GOOD_STREAM.replace(
            "        gCfgChangeBusy = 1u;\n        result = STREAM_CFG_CLAIM_OK;\n"
            "    }\n    taskEXIT_CRITICAL();",
            "        result = STREAM_CFG_CLAIM_OK;\n"
            "    }\n    taskEXIT_CRITICAL();\n"
            "    gCfgChangeBusy = 1u;\n"
            "    taskENTER_CRITICAL();\n    (void)pCfg;\n    taskEXIT_CRITICAL();")
        assert split_cs != _GOOD_STREAM
        _ck("a set between two disjoint critical sections is refused",
            any("2 taskENTER_CRITICAL() and 2 taskEXIT_CRITICAL()" in p
                for p in check_streaming(split_cs)[0]), True)

        # A plain SET is not a test-and-set. Dropping the busy arm leaves a
        # Begin that grants unconditionally -- every other check still passes.
        plainset = _GOOD_STREAM.replace(
            "    } else if (gCfgChangeBusy != 0u) {\n"
            "        result = STREAM_CFG_CLAIM_BUSY;\n", "    ")
        assert plainset != _GOOD_STREAM
        _ck("a Begin that sets but never READS the flag is caught",
            any("never READS it there" in p
                for p in check_streaming(plainset)[0]), True)

        # Round 2 (opus hunter): three forms of CORRECT C that used to red the
        # gate. A false red is how a gate gets deleted, and the `|=` message
        # was the worst of them -- it said "never sets" about code that sets.
        qual = _GOOD_STREAM.replace("static volatile uint32_t gCfgChangeBusy",
                                    "volatile static uint32_t gCfgChangeBusy")
        assert qual != _GOOD_STREAM
        _ck("`volatile static` (legal qualifier order) is accepted",
            check_streaming(qual)[0], [])
        # Round 3 (Qodo): the OPERATOR matters, not only the value. `&= 1u`
        # and `|= 0u` leave the flag exactly as it was; crediting them by RHS
        # alone certified a Begin that never acquires and an End that never
        # releases.
        _ck("`&= 1u` is not taking the claim (it preserves)",
            any("never sets" in p for p in check_streaming(_GOOD_STREAM.replace(
                "        gCfgChangeBusy = 1u;",
                "        gCfgChangeBusy &= 1u;"))[0]), True)
        _ck("`|= 0u` is not releasing it (it is a no-op)",
            any("never clears" in p for p in check_streaming(_GOOD_STREAM.replace(
                "    gCfgChangeBusy = 0u;\n}",
                "    gCfgChangeBusy |= 0u;\n}"))[0]), True)
        # ...and a parenthesised zero is still zero, both ways round.
        _ck("`= (0u)` is not a set",
            any("never sets" in p for p in check_streaming(_GOOD_STREAM.replace(
                "        gCfgChangeBusy = 1u;",
                "        gCfgChangeBusy = (0u);"))[0]), True)
        parenclr = _GOOD_STREAM.replace("    gCfgChangeBusy = 0u;\n}",
                                        "    gCfgChangeBusy = (0u);\n}")
        assert parenclr != _GOOD_STREAM
        _ck("`= (0u)` IS a clear", check_streaming(parenclr)[0], [])
        _ck("a wrapping paren is peeled, an early-closing one is not",
            (_unparen("(0u)"), _unparen("(a) + (0u)")), ("0u", "(a) + (0u)"))

        orset = _GOOD_STREAM.replace("        gCfgChangeBusy = 1u;",
                                     "        gCfgChangeBusy |= 1u;")
        assert orset != _GOOD_STREAM
        _ck("`|= 1u` counts as taking the claim", check_streaming(orset)[0], [])
        andclr = _GOOD_STREAM.replace("    gCfgChangeBusy = 0u;\n}",
                                      "    gCfgChangeBusy &= 0u;\n}")
        assert andclr != _GOOD_STREAM
        _ck("`&= 0u` counts as releasing it", check_streaming(andclr)[0], [])

        # V1 (opus verifier): testing through the public accessor is the
        # same test-and-set, and is if anything the better shape. Rejecting it
        # told the author their test-and-set was "a plain set" -- false.
        via_accessor = _GOOD_STREAM.replace(
            "    } else if (gCfgChangeBusy != 0u) {",
            "    } else if (Streaming_ConfigChangeInProgress()) {")
        assert via_accessor != _GOOD_STREAM
        _ck("a test-and-set through the accessor is accepted as a read",
            check_streaming(via_accessor)[0], [])

        _ck("renaming the claim flag is followed, not flagged",
            check_streaming(_GOOD_STREAM.replace(
                "gCfgChangeBusy", "gClaimHeld"))[0], [])

        # vacuity, streaming side: a reader gutted to a constant leaves the
        # flag undiscoverable, and that must FAIL rather than quietly check
        # nothing.
        gutted_reader = check_streaming(_GOOD_STREAM.replace(
            "    return (gCfgChangeBusy != 0u);", "    return false;"))
        _ck("an unreadable claim flag fails rather than passing",
            any("needs exactly one" in p for p in gutted_reader[0]), True)
        _ck("...and reports no flag", gutted_reader[1], None)
        _ck("a streaming source with no claim primitive at all fails",
            len(check_streaming("int main(void) { return 0; }")[0]) >= 1, True)

        # A `bool` flag cleared with `false` is correct code and must stay
        # clean -- the checker requires only `static volatile`, so the type is
        # not its business and a false red here would be its own defect.
        as_bool = (_GOOD_STREAM
                   .replace("static volatile uint32_t gCfgChangeBusy = 0u;",
                            "static volatile bool gCfgChangeBusy = false;")
                   .replace("        gCfgChangeBusy = 1u;",
                            "        gCfgChangeBusy = true;")
                   .replace("    gCfgChangeBusy = 0u;\n}",
                            "    gCfgChangeBusy = false;\n}")
                   .replace("    return (gCfgChangeBusy != 0u);",
                            "    return gCfgChangeBusy;"))
        assert as_bool != _GOOD_STREAM
        _ck("a bool-typed claim flag cleared with `false` is clean",
            check_streaming(as_bool)[0], [])

        # ---- #977: the INTERLOCK, and the session-start claim itself -------
        # Two conditions in two functions is the arrangement that produced the
        # gap, so each arm is mutated on its own: deleting EITHER direction
        # must go red, or the tree can be returned to the pre-#977 state one
        # half at a time with the gate still green.
        cfg_open = _GOOD_STREAM.replace(
            "    } else if (gSessionStartBusy != 0u) {\n"
            "        result = STREAM_CFG_CLAIM_BUSY;\n"
            "        startHeld = true;\n", "    ")
        assert cfg_open != _GOOD_STREAM
        _ck("the interlock deleted on the CONFIG side is caught",
            any("interlock is open in the config-change direction" in p
                for p in check_streaming(cfg_open)[0]), True)

        start_open = _GOOD_STREAM.replace(
            "    } else if (gCfgChangeBusy != 0u) {\n"
            "        result = STREAM_START_CLAIM_BUSY;\n"
            "        cfgHeld = true;\n", "    ")
        assert start_open != _GOOD_STREAM
        _ck("the interlock deleted on the START side is caught",
            any("interlock is open in the START direction" in p
                for p in check_streaming(start_open)[0]), True)

        # ...and the two arms are INDEPENDENT: neither mutation reports the
        # other's message. Without this, one arm could be gating both and the
        # pair above would pass with half the property implemented.
        _ck("...and the config-side mutation does not claim the START side",
            any("interlock is open in the START direction" in p
                for p in check_streaming(cfg_open)[0]), False)
        _ck("...and the START-side mutation does not claim the config side",
            any("interlock is open in the config-change direction" in p
                for p in check_streaming(start_open)[0]), False)

        # A cross-test HOISTED OUT of the critical section is the TOCTOU the
        # interlock exists to prevent: the other transport can take its claim
        # between the read and the take. Textually the flag is still read in
        # the function, so a checker that only asked "is it mentioned" passes.
        hoisted = _GOOD_STREAM.replace(
            "    StreamingStartClaim result;\n"
            "    bool cfgHeld = false;\n"
            "    taskENTER_CRITICAL();",
            "    StreamingStartClaim result;\n"
            "    bool cfgHeld = (gCfgChangeBusy != 0u);\n"
            "    taskENTER_CRITICAL();").replace(
            "    } else if (gCfgChangeBusy != 0u) {\n"
            "        result = STREAM_START_CLAIM_BUSY;\n"
            "        cfgHeld = true;\n", "    ")
        assert hoisted != _GOOD_STREAM
        _ck("a cross-test hoisted out of the critical section is caught",
            any("interlock is open in the START direction" in p
                for p in check_streaming(hoisted)[0]), True)

        # The START claim must be a test-and-set in its own right. Every arm
        # below was previously unchecked ANYWHERE -- the gate ran on
        # streaming.c and asserted nothing about this half of the file.
        _ck("a session-start Begin that never sets its flag is caught",
            any("never sets gSessionStartBusy" in p
                for p in check_streaming(_GOOD_STREAM.replace(
                    "        gSessionStartBusy = 1u;\n", ""))[0]), True)
        _ck("a session-start End that never clears is caught",
            any("never clears gSessionStartBusy" in p
                for p in check_streaming(_GOOD_STREAM.replace(
                    "    gSessionStartBusy = 0u;\n}", "}"))[0]), True)
        start_plainset = _GOOD_STREAM.replace(
            "    if (gSessionStartBusy != 0u) {\n"
            "        result = STREAM_START_CLAIM_BUSY;\n"
            "    } else if", "    if (0) {\n    } else if")
        assert start_plainset != _GOOD_STREAM
        _ck("a session-start Begin that sets but never READS its flag is caught",
            any("never READS it there" in p
                for p in check_streaming(start_plainset)[0]), True)
        # ...and the accessor must NOT stand in for that read: it answers a
        # question about the OTHER claim. `_reads_name_in` is what makes this
        # arm differ from the config side's, where the accessor IS legitimate.
        start_via_reader = start_plainset.replace(
            "    if (0) {\n    } else if (gCfgChangeBusy != 0u) {",
            "    if (Streaming_ConfigChangeInProgress()) {")
        assert start_via_reader != start_plainset
        _ck("the config accessor is not credited as reading the START flag",
            any("never READS it there" in p
                for p in check_streaming(start_via_reader)[0]), True)

        start_outside = _GOOD_STREAM.replace(
            "    bool cfgHeld = false;\n    taskENTER_CRITICAL();",
            "    bool cfgHeld = false;\n    gSessionStartBusy = 1u;\n"
            "    taskENTER_CRITICAL();").replace(
            "        gSessionStartBusy = 1u;\n"
            "        result = STREAM_START_CLAIM_OK;",
            "        result = STREAM_START_CLAIM_OK;")
        assert start_outside != _GOOD_STREAM
        _ck("a session-start set outside the critical section is caught",
            any("sets gSessionStartBusy outside its critical section" in p
                for p in check_streaming(start_outside)[0]), True)

        start_split = _GOOD_STREAM.replace(
            "        gSessionStartBusy = 1u;\n"
            "        result = STREAM_START_CLAIM_OK;\n"
            "    }\n    taskEXIT_CRITICAL();\n    if (cfgHeld)",
            "        result = STREAM_START_CLAIM_OK;\n"
            "    }\n    taskEXIT_CRITICAL();\n"
            "    gSessionStartBusy = 1u;\n"
            "    taskENTER_CRITICAL();\n    (void)result;\n"
            "    taskEXIT_CRITICAL();\n    if (cfgHeld)")
        assert start_split != _GOOD_STREAM
        _ck("a session-start set between two disjoint sections is refused",
            any("Streaming_BeginSessionStart() contains 2 taskENTER_CRITICAL() "
                "and 2 taskEXIT_CRITICAL()" in p
                for p in check_streaming(start_split)[0]), True)

        # Vacuity, the #977 half: a missing session-start claim must FAIL
        # rather than leave the interlock unchecked. This is the shape the
        # whole file exists to refuse -- a gate that runs and establishes
        # nothing -- and it is why the checker refuses instead of skipping.
        no_start = _GOOD_STREAM[:_GOOD_STREAM.index(
            "StreamingStartClaim Streaming_BeginSessionStart(void) {")]
        _ck("a streaming source with no session-start claim fails",
            any("not found in the streaming source" in p and START_BEGIN in p
                for p in check_streaming(no_start)[0]), True)
        no_end = _GOOD_STREAM.replace(
            "void Streaming_EndSessionStart(void) {\n"
            "    gSessionStartBusy = 0u;\n}\n", "")
        assert no_end != _GOOD_STREAM
        _ck("a session-start claim with no release at all fails",
            any(START_END in p and "never released" in p
                for p in check_streaming(no_end)[0]), True)

        # An AMBIGUOUS session-start flag is refused, not guessed at -- the
        # same stance `claim_flag` takes, and for the same reason.
        ambiguous = _GOOD_STREAM.replace(
            "    bool cfgHeld = false;\n    taskENTER_CRITICAL();",
            "    bool cfgHeld = false;\n    (void)gSomethingElse;\n"
            "    taskENTER_CRITICAL();")
        assert ambiguous != _GOOD_STREAM
        _ck("two candidate session-start flags are refused, not guessed",
            any("needs exactly one to follow the session-start claim" in p
                for p in check_streaming(ambiguous)[0]), True)

        # #1353: the gate's in-flight count is excluded ONLY through
        # GATE_EXIT's decrement. Gut the decrement and the count is a second
        # candidate again -- refused, not silently picked.
        gate_gutted = _GOOD_STREAM.replace(
            "        gGatedCommandsInFlight--;\n", "")
        assert gate_gutted != _GOOD_STREAM
        _ck("an in-flight count GATE_EXIT no longer decrements is refused",
            any("needs exactly one to follow the session-start claim" in p
                for p in check_streaming(gate_gutted)[0]), True)
        gate_renamed = _GOOD_STREAM.replace(
            "void Streaming_ExitGatedCommand(void)",
            "void Streaming_LeaveGatedCommand(void)")
        assert gate_renamed != _GOOD_STREAM
        _ck("a renamed GATE_EXIT is refused, not followed by guesswork",
            any("needs exactly one to follow the session-start claim" in p
                for p in check_streaming(gate_renamed)[0]), True)
        # And the prefix form counts as a decrement too.
        gate_prefix = _GOOD_STREAM.replace(
            "        gGatedCommandsInFlight--;\n",
            "        --gGatedCommandsInFlight;\n")
        assert gate_prefix != _GOOD_STREAM
        _ck("a prefix decrement in GATE_EXIT is recognised",
            check_streaming(gate_prefix)[0], [])
        # The real flag must not be excludable by decrementing it in
        # GATE_EXIT... it would then be invisible; pin that this is NOT a
        # silent pass: with the flag excluded no candidate remains -> refused.
        flag_decremented = _GOOD_STREAM.replace(
            "        gGatedCommandsInFlight--;\n",
            "        gGatedCommandsInFlight--;\n        gSessionStartBusy--;\n")
        assert flag_decremented != _GOOD_STREAM
        _ck("decrementing the start flag in GATE_EXIT does not hide it silently",
            any("needs exactly one to follow the session-start claim" in p
                for p in check_streaming(flag_decremented)[0]), True)

        # A rename of EITHER flag must be followed, not reported.
        _ck("renaming the session-start flag is followed, not flagged",
            check_streaming(_GOOD_STREAM.replace(
                "gSessionStartBusy", "gStartHeld"))[0], [])

        # And the #977 checks must still run when the CONFIG flag is
        # undiscoverable: an unreadable reader must not silently disarm the
        # interlock half as well. (Both directions become unverifiable, which
        # is reported -- not passed.)
        gutted_both = _GOOD_STREAM.replace(
            "    return (gCfgChangeBusy != 0u);", "    return false;")
        _ck("an unidentifiable config flag reports the interlock as unchecked",
            any("interlock could NOT be checked in either direction" in p
                for p in check_streaming(gutted_both)[0]), True)

        # vacuity: a file with no table must FAIL, not pass quietly
        probs, n3 = check("int main(void) { return 0; }")
        _ck("an unreadable table fails rather than passing", len(probs) >= 1, True)
        _ck("...and reports nothing examined", n3, 0)
        _ck("...with a message naming the refusal",
            any("could not read" in p for p in probs), True)
    finally:
        KNOWN_MEM_SETTERS = saved
    self_test_claims()

    bad = _CHECKS.count(False)
    print("self-test: %d/%d checks passed" % (_CHECKS.count(True), len(_CHECKS)))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--scpi", default=None,
                    help="path to SCPIInterface.c (default: under --root); "
                         "also substituted for it in the #896 sweep")
    ap.add_argument("--streaming", default=None,
                    help="path to streaming.c, where the claim primitive "
                         "lives (default: under --root); also substituted "
                         "for it in the #896 sweep")
    ap.add_argument("--root", default=".",
                    help="repo root, for the #896 sweep of %s and the "
                         "reviewed lists" % SCPI_DIR)
    ap.add_argument("--self-test", action="store_true",
                    help="run the built-in checks and exit (no source needed)")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    if_rel = SCPI_DIR + "/SCPIInterface.c"
    scpi_given = args.scpi is not None
    streaming_given = args.streaming is not None
    if not scpi_given:
        args.scpi = os.path.join(args.root, if_rel)
    if not streaming_given:
        args.streaming = os.path.join(args.root, CLAIM_PRIMITIVE_FILE)

    for path, flag in ((args.scpi, "--scpi"), (args.streaming, "--streaming")):
        if not os.path.isfile(path):
            sys.exit("error: %r not found (run from the repo root, or pass %s)"
                     % (path, flag))

    def _read(path):
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            return fh.read()

    problems, examined = check(_read(args.scpi))
    streaming_src = _read(args.streaming)
    stream_problems, claimflag = check_streaming(streaming_src)
    problems = problems + stream_problems
    startflag, _ = session_start_flag(strip_c_comments(streaming_src), claimflag)

    # #896: every claim in every SCPI source, by shape.
    # An explicit --scpi / --streaming file REPLACES its tree copy in the
    # sweep too. Reading the table from the override but the functions from
    # the tree audited two different files (codex r2, PR #1450).
    scpi_files, other_files = read_sources(args.root)
    if scpi_given:
        scpi_files[if_rel] = _read(args.scpi)
    if streaming_given:
        other_files[CLAIM_PRIMITIVE_FILE] = streaming_src
    claimed, errs = read_list(os.path.join(args.root, CLAIMED_LIST),
                              needs_reason=False)
    reviewed, errs2 = read_list(os.path.join(args.root, REVIEWED_LIST))
    macros = macro_map(dict(read_all_sources(args.root),
                            **scpi_files, **other_files))
    claim_problems, claim_summary = check_claims(
        scpi_files, other_files, scpi_files[if_rel], claimed, reviewed,
        macros)
    problems = problems + errs + errs2 + claim_problems

    if problems:
        print("FAIL: config-change claim-path check (%d SYSTem:MEMory:* "
              "setters examined; #896 sweep below)" % examined)
        for p in problems:
            print("  - %s" % p)
        return 1
    # States ALL THREE halves, because the CI gate re-runs on streaming.* and a
    # summary naming only the SCPI half would report a pass on a file it had
    # not spoken about. #977 added the third clause for the same reason: a
    # summary that stopped at the config claim would say nothing about the
    # interlock it had just established.
    print("OK: all %d SYSTem:MEMory:* setters take the claim via %s(), which "
          "uses its verdict and holds it across the dispatch; %s() sets and "
          "%s() clears %s, the set inside a single critical section that also "
          "reads it; and the two claims INTERLOCK -- %s() reads %s and %s() "
          "reads %s, each inside its own single critical section (#977)"
          % (examined, CLAIM_HELPER, CLAIM_BEGIN, CLAIM_END, claimflag,
             CLAIM_BEGIN, startflag, START_BEGIN, claimflag))
    print("OK: #896 claim sweep -- %s; every taker has the recognised shape "
          "or a reviewed reason, everything it dispatches is reachable only "
          "through it, and the claim-holding commands equal %s"
          % (claim_summary, CLAIMED_LIST))
    return 0


if __name__ == "__main__":
    sys.exit(main())
