#!/usr/bin/env python3
"""A SCPI command without `?` must not write to the response stream (#1274).

## The hazard

In IEEE 488.2 a program message without `?` produces no response, so a client
that sends one does not read a reply. Any text the device writes therefore
stays in the input buffer and **the next query reads it as its own answer**.
Measured on hardware at `4ec4f91c`: `SYSTem:LOG:CLEar` then `*IDN?`, written
back to back, puts `Log cleared` where the identity belongs; `SD:CRC` with the
card disabled puts two lines there. Nothing is lost -- the reply is
MISATTRIBUTED, and the number of stray lines varies with which command ran
before it, so no fixed skip count on the client side can fix it.

This gate is **stage 1** of #1274: stop new instances. It changes no firmware
behaviour. Removing the existing texts is stage 3 and waits on daqifi-core,
which parses two of them (`LOG:LEVel`'s acknowledgement is its return value,
and the SD paths match `No SD Card Detected`), so the allowlist below is the
population at the time of writing, not an endorsement of it.

## What this gate is: a TRIPWIRE, NOT A PROOF

It catches the DIRECT and COMMON forms of a non-query command writing to the
response stream. It is not a proof that no such command exists, and a pass
does not mean none writes: the "Known misses" list below is a set of shapes
that pass while the command writes, and an audit may find more.

What it does check: for every entry in the command table whose pattern does not
END in `?` (libscpi's rule, utils.c:522; fixed in round 8, so an optional
`[?]` suffix is a non-query), it follows the registered callback through a textual call graph over our
sources AND libscpi's, and reports a callback that reaches a response-stream
write -- `scpi_printf`, `SCPI_Result*`, `SCPI_Write*`, `UsbCdc_WriteToBuffer`
or `UsbCdc_WriteStreamToBuffer` (the USB response queue; called, OR named without
a call, since a sink whose address is taken is a sink that will be called), or
a `->write(...)` transport call. Where it meets an indirection it does not
recognise, it tries to refuse rather than skip (best effort, see below).

## Known misses (each one fails SILENT: the gate passes while the command writes)

There are ELEVEN. Round 8 is the FINAL round: later findings are tracked as
tooling leftovers in daqifi/daqifi-nyquist-firmware#1352. Each is a deliberate limit of a textual tripwire, accepted by
the operator's round-5 ruling ("1277: narrow") rather than chased with another
matcher:

1. A member store whose right side is a `?:` or a cast, and member-to-member
   copies (`h.run = 1 ? Writer : Quiet;`, `h.run = (cb_t)Writer;`,
   `h.run = g.run;`).
2. A local function pointer that shares a name with a file-scope function
   (`void (*Quiet)(scpi_t *) = Writer; Quiet(context);` resolves to the
   unrelated `Quiet`).
3. Context passed through a call the tool resolved INDIRECTLY
   (`fp = Relay; fp(context);`): Relay's parameter is not treated as carrying
   the context.
4. An identifier ending in `_t` is assumed to be a type (`hook_t(context)`,
   with `hook_t` a function pointer, is not refused).
5. A parenthesised context alias (`void *alias = (context);`) is read as a
   cast and dropped.
6. A function that RETURNS its context argument is not treated as an alias.
7. Stores through a struct's own address (`memcpy(&s, ...)`, a union) are not
   treated as member stores.
8. A call through a named but unresolved pointer that receives NO context is
   not refused.
9. A designated initializer inside a MACRO (`#define INIT { .run = Writer }`,
   `static struct Hook h = INIT;`, `h.run(context);`): the member is treated
   as resolved but its callback edge is never added, because macro bodies are
   not read for member targets.
10. The table rule below covers arrays declared `scpi_command_t <name>[] = {`
   (EMPTY brackets). An explicitly sized array (`scpi_command_t t[3] = {...}`)
   is neither checked nor refused.
11. A direct `wifi_tcp_server_WriteBuffer` call is not treated as a sink. The
   round-8 attempt to add it as a sink moved the real tree from 15 to 16
   writers (new: `SYSTem:POWer:STATe` / `SCPI_SetPowerState`, which reaches
   it via `microrl_echo`), so it was reverted and not allowlisted.

The command-table allowlist (round 7) supersedes the round-5 and round-6
table fixes (NULL-prefixed pattern, positional registration): every table
shape they refused is also refused by the rule below, which is not a list of
shapes.

## The table rule (round 7)

The rule applies to arrays declared `scpi_command_t <name>[] = {` (empty
brackets); a sized array is Known miss 10. Every item of EVERY such array must be
exactly one designated `.pattern = "<one string literal>"` plus
`.callback = <identifier>` (either order, one of each, nothing else), or, as
the LAST item of its array, the terminator (`.pattern = NULL` with a
`.callback`, or `{0}`). Anything else fails the gate, naming the array and the
item: a preprocessor directive line inside the array, a macro element, a
positional entry, a repeated or missing designator, an extra field, a
non-literal pattern, a cast, a NULL pattern that is not last, text between
items. The registrations the rest of the gate examines are the items this
rule accepted, so nothing accepted can bypass analysis. The older `.pattern`
text count and structural count are kept as a second opinion.

The allowlist is **shrink-only**: an entry that no longer writes FAILS the
gate. Otherwise the list rots quietly as stage 3 lands, and a file of stale
exemptions reads exactly like a file of live ones. Same both-directions rule
as `log_budget.py`.

## What it does NOT claim (no control flow over-approximates; macro bodies are not read for member targets, which under-approximates: Known miss 9)

- **Nothing about reachability of a branch.** A write behind a condition that
  can never be true still counts. This is a textual call graph with no control
  flow, the same stated limit as `scpi_claim_path.py` (#896).
- **Nothing about the preprocessor.** `cdef`'s view blanks directives but does
  not evaluate them, so a call inside `#if 0` still counts, and a macro
  defined twice under `#if`/`#else` contributes BOTH bodies. For control flow
  that over-approximates, which produces a FALSE POSITIVE and costs an
  argument. It does NOT over-approximate everywhere: macro bodies are not read
  for member targets, so a designated initializer inside a macro is a missed
  edge (Known miss 9), and the opposite of a false positive costs a missed
  defect.
- **Nothing about `**ERROR` lines.** Every queued error also prints one, from
  the transport error callbacks (`SCPI_USB_Error`, `SCPI_TCP_Error`). That is
  broader than these commands: it fires for every queued error, on any
  command, query or not. It IS part of #1274 (the operator's scope call:
  "stay true and consistent to scpi"), but it is stage 3's removal, not
  stage 1's gate. libscpi reaches those callbacks through
  `context->interface->error(...)`, and those two call sites are DECLARED in
  `scpi_nonquery_write-indirect.txt` rather than followed -- see below.
- **Nothing about whether a `?` command writes.** A query SHOULD write. Those
  are reported only under `--list` as context.

## How libscpi is read (round 3)

`scpi_printf` and the `SCPI_Result*` family are DEFINED in
`firmware/src/libraries/scpi/libscpi/`. Until round 3 that directory was left
out of the graph, on the strength of a note from an earlier throwaway scan
that "`SCPI_ParamCopyText` reached `SCPI_Result*` and dragged innocent
callbacks in with it". So every libscpi callee was a silent LEAF, and the
audit reproduced the consequence: a non-query callback calling
`SCPI_CoreIdnQ(context)` -- which writes the identity -- passed the gate.

That note was MEASURED in round 3, not trusted, and it is wrong as stated.
Indexing libscpi into this graph (228 functions in `src`, 31 of which name
a sink directly, plus 141 macros, 11 of them writing), the ONLY route from the parameter/error helpers to a sink is
`SCPI_ErrorPush -> SCPI_ErrorPushEx -> SCPI_ErrorEmit ->
context->interface->error(...) -> SCPI_USB_Error`: the `**ERROR` line above,
which this gate explicitly does not claim. With those two `->error` call
sites declared, `SCPI_ParamCopyText` and every other `SCPI_Param*` reach no
sink, and the eight libscpi table callbacks (`*CLS`, `*ESE`, `*OPC`, `*SRE`,
`*WAI`, `STATus:PRESet`, `STATus:OPERation:ENABle`,
`STATus:QUEStionable:ENABle`) are ANALYSED instead of declared unanalysable
-- the hand-checked `scpi_nonquery_write-unresolved.txt` entries for them
are gone, because the gate now does what that file's comment said had been
done by hand.

So libscpi is a SECOND LAYER of the same graph (`libraries/scpi/libscpi/src`
and `.../inc/scpi`, macros included), resolved with one rule: a call from our
code resolves to our definition when there is one and to libscpi's
otherwise; a call from libscpi resolves inside libscpi only. libscpi reaches
our code back only through the transport interface, which is followed like
any other member call.

There is one more declared boundary: libscpi's PARSER ENTRY POINTS
(`SCPI_Input`, `SCPI_Parse`). They really do write -- they execute whatever
command arrives, and add the `;` and newline framing of a query's reply --
and our transports call them from the console callback
`microrl_commandComplete`. That callback is registered (passed as a pointer
argument, which this graph counts as a call) by `wifi_tcp_server_Initialize`,
which the WiFi pump reaches from `SYSTem:POWer:STATe`, so the parser's
writes would land on a command that only powers the board. The parse those
writes belong to is a LATER command on the transport, analysed under its own
registration. A call to a parser entry point may therefore be declared in
`scpi_nonquery_write-indirect.txt`; a declaration naming any other callee is
refused, so the list cannot be used to cut an ordinary writer.

## Why an unnamed callee that receives the context is refused (round 3, best effort)

A call that resolves to nothing used to be a silent leaf. That is only safe
for a callee that cannot reach the stream, and the one thing that lets a
callee reach the stream is the context. So a call whose arguments visibly
mention a context -- an identifier declared `scpi_t`, or a parameter some
caller binds to one, followed through macros and helpers where the tool can
see it -- and whose target this graph cannot name is refused. This is a
heuristic: see the Known misses above for the shapes it does not see. Before
refusing, three things are tried, in order:

* `(f)(x)`, `(*f)(x)`, `((f))(x)` are normalised to `f(x)` (a cast such as
  `(uint32_t)(x)` is left alone), so a parenthesised callee is followed --
  `(SCPI_ResultInt32)(context, 7)` was a miss;
* a LOCAL function pointer is resolved through the assignments to it in the
  same body (`fp = Writer;`, `void (*fp)(...) = Writer;`, either arm of a
  `?:`), and an edge added to each target; any assignment it cannot name,
  or its address escaping, leaves it unresolved;
* a call through a function-pointer PARAMETER is resolved at its call sites:
  every caller must pass a function this graph knows (each of which the
  pointer-argument rule already edges from the caller), and the function's
  own address must never be taken, or its call sites are not all visible.

What survives is either a defect to fix or a callee that truly has no
source here -- the toolchain's `memset`, say. Those, and only those, are
declared one call site per line in `scpi_nonquery_write-external.txt`,
`<file>:<line>`, and a declaration cannot mask a write: it applies only to a
callee that resolves to NOTHING, so the day that name is defined in the scan
set the call is followed and the line is reported stale.

## Why a function-pointer argument must be followed or refused

`SCPI_RunSessionStartClaimed(context, SCPI_WifiFindRateClaimed, ...)` passes a
callback that writes. An edge rule keyed on "identifier followed by `(`" never
sees it, and the resulting miss is a FALSE NEGATIVE -- the gate reports a pass
on a command that writes. So an argument that resolves to a known function
becomes an edge, and an indirection this file recognises as unresolvable is
refused (reported, gate fails) rather than assumed harmless. A refusal costs a
human five minutes; a silent miss is the defect shipping.

## Round 4: prefer refusing what is not understood (best effort)

Rounds 2 and 3 each added matchers for the shapes an audit had reproduced,
and each next audit found more (r2: 4, r3: 9 in 5 classes). Round 4 leaned the
other way: inside the examined closure a call is treated as understood when it
has one of the forms this file recognises -- a NAMED callee that resolves (into
our sources or libscpi's), a sink, a word on `_NOT_CALLEES`, a cast, a local
or parameter pointer whose values the tool can name, a declared sourceless
callee -- and several other forms are refused by CLASS, not by shape. This is a
heuristic that reduces misses, not a guarantee of refusal (the round-4 audit
reproduced eight shapes it does not catch; the Known misses above now number eleven):

* **Macro uses.** Every macro a function body NAMES is followed, called or
  not: `AUDIT_ACK;` and `REPLY;` (a `do {} while (0)` body) expand in place
  exactly like `REPLY(...)`. A macro naming a macro is followed again, so
  the chain is transitive. A macro inherits its user's context names, since
  it expands in the user's scope.
* **Computed callees.** A callee that is not a plain name -- `hooks[0](...)`,
  `hooks[i](...)`, `get()(...)`, `(a ? f : g)(...)` -- is REFUSED, with or
  without a context argument (a global context needs none). The real tree
  has none.
* **Members.** A member call is followed through the functions the tool finds
  assigned to that member (plain stores and designated initialisers), and is
  treated as resolved when each of those names a function, NULL, a constant
  or another member; its address is never taken; a struct or union declaring
  it is in the scan set; and no POSITIONAL initialiser (or compound literal)
  of such a type, or of one embedding it, names anything. Otherwise it is an
  indirection, declared or refused as before. Stores it does not parse (Known
  miss 1) are not seen.
* **Aliases.** An lvalue assigned or initialised from the context itself (a
  name, or a member/element chain ending in one, under `&`, `*` and `?:`)
  is treated as carrying it, iterated to a fixed point, so `c2 = c1; c1 =
  context; fp(c2);` is refused like `fp(context)`. Best effort: Known misses
  3, 5 and 6 are aliasing shapes it does not follow.

Measured on the real tree at 74131e64 + E, the inversion adds ZERO
refusals and the same 15 allowlisted writers remain. Its first draft added
23 (20 from treating DATA read through a context, `n = context->idx`, as an
alias; 2 from reading `&&` as address-of; 1 from a same-named `bool active`
being assigned `false`); each was a defect of the draft, not of the tree,
and was narrowed in a way that cannot hide a function value.

The residuals from this round (a function that RETURNS its context argument,
stores through a struct's own address, a named unresolved pointer receiving NO
context) are Known misses 6, 7 and 8 above, and they fail SILENT.

## Why a definition the grammar misreads is refused

`cdef.compiler_view` raises `UnreadDefinition` when a body at file scope is
not read as its own definition -- a LEADING `__attribute__((...))` lost the
function entirely, TWO stacked prefixes made it a function NAMED
`__attribute__`, and a writer defined either way was invisible to every
caller (round 3). The refusal surfaces here as a gate failure naming the
line.
"""
import argparse
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from cdef import (AmbiguousDefinition, _open_paren_of,  # noqa: E402
                  compiler_view, line_comment_end, literal_end,
                  open_hook_rows, parameters_before, splice)

# ---------------------------------------------------------------------------
# The command table.
#
# Copied in SHAPE from scpi_wiki_sync.registered_patterns, not imported: the
# repo's convention is that the shared primitives live in cdef.py and the
# gates do not depend on each other (scpi_sd_arm_path.py says the same of
# scpi_claim_path.py). What is deliberately carried over is the
# PARSE-COMPLETENESS GUARD -- an entry spelled in a form the regex does not
# understand must fail the gate, not be dropped. A checker that silently skips
# the command it was written to catch reports a pass.
# ---------------------------------------------------------------------------
_REGISTRATION = re.compile(
    r'\.pattern\s*=\s*((?:"[^"]*"\s*)+),\s*\.callback\s*=\s*([A-Za-z_]\w*)'
    r'(?=\s*[,}])')   # r4: ANCHORED -- `cond ? A : B` must not parse as `cond`
_PATTERN_FIELD = re.compile(r"\.pattern\s*=")
# r5: the sentinel is the COMPLETE initializer -- a bare NULL followed by `,`
# or `}`. `.pattern = NULL ? "X" : "SYST:AUDIT"` merely STARTS with NULL; it is
# a live command, is not a sentinel, and must fail the completeness guard.
_NULL_SENTINEL = re.compile(r"\.pattern\s*=\s*NULL\s*(?=[,}])")
_ONE_LITERAL = re.compile(r'"([^"]*)"')

# The response-stream sinks. `SCPI_Result` and `SCPI_Write` are matched as
# PREFIXES so a newly added result function is covered the day it lands,
# rather than the day someone remembers to extend a list -- the gate's failure
# co-occurs with the thing it guards. Matched as a NAME, not only as a call:
# `fp = SCPI_ResultInt32; fp(context, 7);` and `Runner(context,
# SCPI_ResultText)` name the sink without a `(` after it, and a sink whose
# address is taken is a sink that will be called (round 3).
# UsbCdc_WriteStreamToBuffer (fw#1643): the stream's own entry to the same
# USB queue, split out of UsbCdc_WriteToBuffer so only it is measured.
_SINK_NAMES = r"(?:SCPI_Result\w*|SCPI_Write\w*|scpi_printf|UsbCdc_WriteToBuffer|UsbCdc_WriteStreamToBuffer)"
_SINK = re.compile(r"\b" + _SINK_NAMES + r"\b|(?:->|\.)\s*write\s*\(")
_SINK_NAME = re.compile(_SINK_NAMES + r"\Z")

# An indirect call through a member. `->write(`/`.write(` is the transport
# sink above; any OTHER member call inside the examined closure is an
# indirection this file cannot resolve, and is refused.
_MEMBER_CALL = re.compile(r"(?:->|\.)\s*([A-Za-z_]\w*)\s*\(")
_DIRECT_CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
# `.flush = SCPI_USB_Flush` / `ctx.active = MainState` -- a function assigned
# to a struct field, which is how a vtable call becomes resolvable.
# #1352 (from #1277): parentheses may close between the member and `=`
# (`(h.run) = Writer;`), may wrap the target (`h.run = (Writer);`), and the
# store may end at a `)` (`if ((h.run = Writer))`). A cast on the right is
# still Known miss 1: `(cb_t)Writer` is followed by a name, not by an end.
# The `)`s before `=` (group 2) count only where they wrap the lvalue, which
# build() checks with _parens_wrap: `*Slot(h.run) = Quiet;` is no store to
# `run` (#1462 r1).
_MEMBER_ASSIGN = re.compile(
    r"(?:\.|->)\s*([A-Za-z_]\w*)((?:\s*\))*)\s*=\s*&?\s*(?:\(\s*)*"
    r"([A-Za-z_]\w*)(?:\s*\))*\s*[,;})]")
_IDENT = re.compile(r"[A-Za-z_]\w*")

_EXCLUDED = ("third_party", "libraries", "config")

# The second layer (see "How libscpi is read").
_LIBSCPI = "libraries/scpi/libscpi/"
_LIBSCPI_DIRS = ("libraries/scpi/libscpi/src", "libraries/scpi/libscpi/inc/scpi")
# libscpi's parser entry points: the only DIRECT callees a declaration in the
# indirect list may cut, and only where they resolve into libscpi.
_DISPATCHERS = ("SCPI_Input", "SCPI_Parse")

# Words followed by `(` that are not calls of anything this graph could name.
_CONTROL_HEADS = frozenset(("if", "while", "for", "switch"))
_NOT_CALLEES = frozenset(
    "if while for switch return sizeof defined do case else goto _Alignof "
    "alignof __alignof__ _Static_assert static_assert __attribute__ "
    "__attribute typeof __typeof__ __typeof __asm__ __asm asm _Generic "
    "__extension__".split())
_C_TYPE_WORDS = frozenset(
    "void char short int long float double signed unsigned _Bool bool const "
    "volatile struct union enum".split())
# A word that declares a context: `scpi_t * context`, `scpi_t ctx`.
# #1352 (from #1277): every qualifier C11 and GCC allow between `*` and the
# name, and a GNU attribute there. Without them `scpi_t * restrict context`
# declared a context named `restrict`.
_CTX_QUALIFIER = (r"\bconst\b|\bvolatile\b|\brestrict\b|\b_Atomic\b"
                  r"|\b__(?:const|volatile|restrict)(?:__)?\b"
                  r"|\b__attribute(?:__)?\s*\(\((?:[^()]|\([^()]*\))*\)\)")
_CTX_DECL = re.compile(
    r"\bscpi_t\b(?:\s|\*|" + _CTX_QUALIFIER + r")*([A-Za-z_]\w*)")


def joined_text(raw):
    """The splice-joined text, comments blanked, LITERALS KEPT.

    The table parse needs the `.pattern` strings, so it cannot read cdef's
    `mask()`/matchmask -- those blank literals too, which erases the very
    thing being parsed. (My first version did exactly that and the parse
    guard caught it: 1 declared field, 0 parsed.) It still must not read RAW
    text: a backslash-newline can CREATE a comment marker, and #1066 is open
    against `scpi_wiki_sync.strip_c_comments` for precisely that. So splice
    first -- cdef's own phase 2 -- then blank comments only, ending each
    literal and line comment exactly where cdef ends it, so this view and the
    code view cannot disagree about where either begins.
    """
    text = splice(raw)[0]
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        if ch in ('"', "'"):
            i = literal_end(text, i, already_spliced=True)   # kept verbatim
            continue
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            end = line_comment_end(text, i, already_spliced=True)
        elif ch == "/" and i + 1 < n and text[i + 1] == "*":
            found = text.find("*/", i + 2)
            end = n if found < 0 else found + 2
        else:
            i += 1
            continue
        for j in range(i, end):
            if out[j] != "\n":
                out[j] = " "                 # length and lines preserved
        i = end
    return "".join(out)


_TABLE_OPEN = re.compile(r"\bscpi_command_t\s+\w+\s*\[\s*\]\s*=\s*\{")


def _structural_check(live_src):
    """(unparsed, entries, parsed, terminators) for the command table.

    Walks `scpi_commands[] = { ... }` brace-depth aware, skipping string and
    character literals (a `}` inside a string is not a brace), over the
    comment-blanked view. Each top-level `{ ... }` is one initializer; it must
    contain exactly one parsed registration, or be the bare-NULL terminator.
    Anything else -- including a top-level element that is not a brace at all
    (a macro such as `CMD("X", Cb),`) -- is returned in `unparsed`.
    """
    m = _TABLE_OPEN.search(live_src)
    if not m:
        return ["<no scpi_command_t table found>"], 0, 0, 0
    text, n = live_src, len(live_src)
    i = m.end()
    depth = 1
    start = None
    entries = []          # initializer bodies, braces excluded
    loose = []            # top-level text that is not inside a brace pair
    cur = []
    while i < n and depth > 0:
        ch = text[i]
        if ch in ('"', "'"):
            j = literal_end(text, i, already_spliced=True)
            if depth == 1:
                cur.append(text[i:j])
            i = j
            continue
        if ch == "{":
            if depth == 1:
                start = i + 1
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 1 and start is not None:
                entries.append(text[start:i])
                start = None
            elif depth == 0:
                break
        elif depth == 1:
            cur.append(ch)
        i += 1
    for tok in "".join(cur).split(","):
        t = tok.strip()
        if t and not t.startswith("#"):
            loose.append(t)
    unparsed, parsed, term = [], 0, 0
    for body in entries:
        flat = " ".join(body.split())
        # The closing brace is not in `body`; the anchored patterns need the
        # `,`/`}` that ends the initializer, so put one back.
        closed = body + "}"
        regs = _REGISTRATION.findall(closed)
        fields = len(_PATTERN_FIELD.findall(closed))
        # r7: `.callback` first, and `{0}`, are legal spellings (see the
        # allowlist below); this older reading must not refuse them.
        if (len(regs) == 1 and fields == 1) or _ITEM_ROW.match(body):
            parsed += 1
        elif (not regs and fields == 1 and _NULL_SENTINEL.search(closed)) \
                or _ITEM_ZERO.match(body):
            term += 1
        else:
            unparsed.append("{" + flat + "}")
    for t in loose:
        unparsed.append(" ".join(t.split()))
    return unparsed, len(entries) + len(loose), parsed, term


# r7 (coordinator ruling: ONE positive rule instead of a fourth refusal list).
# Three audit rounds running found a hole in what the table check REFUSED
# (a directive-wrapped macro, a decoy array ahead of the real one, a repeated
# designator). The rule below inverts it: every item of EVERY
# `scpi_command_t <name>[] = {...}` array must be exactly
#     { .pattern = "<one string literal>", .callback = <identifier> [,] }
# (the two designators in either order, one of each, nothing else), or, as
# the LAST item of its array, the terminator
#     { .pattern = NULL, .callback = <identifier> [,] }   or   {0}
# Anything else fails the gate by name. The registrations the rest of the gate
# examines are taken from the items this rule accepted, so nothing accepted
# can bypass analysis.
_LITERAL = r'"[^"\\\n]*"'
_IDENT_RE = r"[A-Za-z_]\w*"
_PAT_F = r"\.pattern\s*=\s*(?P<pat>%s)" % _LITERAL
_CB_F = r"\.callback\s*=\s*(?P<cb>%s)" % _IDENT_RE
# #1353: an optional THIRD designator, `.tag`, read by the mid-stream command
# gate (SCPIInterface.h, SCPI_TAG_*). It must come LAST, at most once, and its
# value must be one or more SCPI_TAG_* names joined by `|` -- never a number or
# another macro, so "an extra field is REFUSED" still holds for anything else
# (`.tag = 1` included). The rule stays positive: a tag spelling this does not
# name fails the gate by item, exactly like an unknown field.
# #1401: a term may also be SCPI_MAXP(<decimal>), the most parameters the
# row's callback can read (pinned by scpi_param_bound.py) -- still a named
# macro with a literal argument, never a bare number.
_TAG_TERM = r"(?:SCPI_TAG_[A-Z_]+|SCPI_MAXP\(\s*\d+\s*\))"
_TAG_F = (r"\.tag\s*=\s*(?P<tag>%s(?:\s*\|\s*%s)*)"
          % (_TAG_TERM, _TAG_TERM))
_ITEM_ROW = re.compile(
    r"\A\s*(?:%s\s*,\s*%s|%s\s*,\s*%s)(?:\s*,\s*%s)?\s*,?\s*\Z"
    % (_PAT_F, _CB_F,
       _CB_F.replace("?P<cb>", "?P<cb2>"),
       _PAT_F.replace("?P<pat>", "?P<pat2>"),
       _TAG_F))
_NULL_PAT_F = r"\.pattern\s*=\s*NULL"
_ITEM_TERM = re.compile(
    r"\A\s*(?:%s\s*,\s*%s|%s\s*,\s*%s)\s*,?\s*\Z"
    % (_NULL_PAT_F, _CB_F,
       _CB_F.replace("?P<cb>", "?P<cb2>"), _NULL_PAT_F))
_ITEM_ZERO = re.compile(r"\A\s*0\s*\Z")


def _brief(text, limit=70):
    flat = " ".join(text.split())
    return flat if len(flat) <= limit else flat[:limit] + "..."


def _array_items(text, body_start):
    """(items, problems) for the array whose `{` precedes body_start.

    `items` is the inner text of each top-level brace group, in order.
    Anything at the top level that is not one brace group, or a comma between
    groups, is returned in `problems` as its (truncated) text -- including
    every preprocessor directive line, which is refused regardless of content
    unless it is a test-hook switch around whole rows (cdef.open_hook_rows).
    """
    text = open_hook_rows(text)
    n = len(text)
    i = body_start
    items, problems = [], []
    expect_sep = False        # a brace group was just read
    line_start = True         # only whitespace since the last newline
    while i < n:
        ch = text[i]
        if ch == "\n":
            line_start = True
            i += 1
            continue
        if ch in _WS:
            i += 1
            continue
        if ch == "}":
            return items, problems
        if ch == ",":
            if not expect_sep:
                problems.append("stray ',' (empty item)")
            expect_sep = False
            line_start = False
            i += 1
            continue
        if ch == "#" and line_start:
            end = text.find("\n", i)
            end = n if end < 0 else end
            problems.append("preprocessor directive %r" % _brief(text[i:end]))
            i = end
            continue
        if ch == "{" and not expect_sep:
            depth, j = 1, i + 1
            while j < n and depth:
                c = text[j]
                if c in ('"', "'"):
                    j = literal_end(text, j, already_spliced=True)
                    continue
                if c == "{":
                    depth += 1
                elif c == "}":
                    depth -= 1
                j += 1
            if depth:
                problems.append("unterminated item %r"
                                % _brief(text[i:i + 70]))
                return items, problems
            items.append(text[i + 1:j - 1])
            expect_sep = True
            line_start = False
            i = j
            continue
        # Anything else at the top level: read to the next top-level comma
        # or the array's closing brace, so the report names the whole text.
        j, depth = i, 0
        while j < n:
            c = text[j]
            if c in ('"', "'"):
                j = literal_end(text, j, already_spliced=True)
                continue
            if c == "{":
                depth += 1
            elif c == "}":
                if depth == 0:
                    break
                depth -= 1
            elif c == "," and depth == 0:
                break
            j += 1
        problems.append("non-initializer text %r" % _brief(text[i:j]))
        expect_sep = False
        line_start = False
        i = j
    problems.append("array is not closed")
    return items, problems


def _table_allowlist(live_src):
    """(rows, problems): the r7 rule applied to every command array.

    `rows` is [(pattern, callback)] from the ACCEPTED designated items only.
    """
    rows, problems = [], []
    opens = list(_TABLE_OPEN.finditer(live_src))
    if not opens:
        return rows, ["<no scpi_command_t array found>"]
    for m in opens:
        name = re.search(r"scpi_command_t\s+(\w+)", m.group(0)).group(1)
        items, bad = _array_items(live_src, m.end())
        problems.extend("%s[]: %s" % (name, b) for b in bad)
        for k, inner in enumerate(items):
            last = k == len(items) - 1
            row = _ITEM_ROW.match(inner)
            if row:
                pat = row.group("pat") or row.group("pat2")
                cb = row.group("cb") or row.group("cb2")
                rows.append((pat[1:-1], cb))
                continue
            if _ITEM_ZERO.match(inner) or _ITEM_TERM.match(inner):
                if not last:
                    problems.append("%s[]: terminator %r is not the last "
                                    "item" % (name, _brief(inner)))
                continue
            problems.append("%s[]: item %r is not exactly one designated "
                            ".pattern string + .callback identifier, or the "
                            "last-item terminator" % (name, _brief(inner)))
    return rows, problems


def registered(scpi_c):
    """[(pattern, callback)] in table order, with a completeness guard."""
    if not os.path.exists(scpi_c):
        sys.exit("error: %r not found. If the SCPI command table moved, pass "
                 "--scpi <path> and update "
                 ".github/workflows/scpi-nonquery-write.yml." % scpi_c)
    with open(scpi_c, encoding="utf-8", errors="replace") as fh:
        raw = fh.read()
    live_src = joined_text(raw)
    # r7: the positive rule over EVERY array comes first, and ITS rows are
    # what the gate examines. The older checks below are kept as a second
    # opinion over the same text.
    rows, bad = _table_allowlist(live_src)
    if bad:
        sys.exit("error: %r: the command table does not satisfy the "
                 "allowlist (every item of every scpi_command_t array must "
                 "be exactly one designated .pattern string + .callback "
                 "identifier, or the last-item terminator): %s."
                 % (scpi_c, "; ".join(bad)))
    declared = (len(_PATTERN_FIELD.findall(live_src))
                - len(_NULL_SENTINEL.findall(live_src)))
    if declared != len(rows):
        sys.exit("error: %r has %d live '.pattern =' command fields but only "
                 "%d parsed as registrations. An entry uses a form this "
                 "checker does not understand and would be silently omitted "
                 "-- so a non-query command that writes could never be "
                 "reported. Extend _REGISTRATION in "
                 "tools/lint/scpi_nonquery_write.py."
                 % (scpi_c, declared, len(rows)))
    # r6 (audit r5 findings 0/2): the count above comes from the `.pattern`
    # TEXT, so a positional entry `{"SYST:AUDIT", Writer},` has no `.pattern`
    # to count and `declared == rows` still held. Count from the table's
    # STRUCTURE instead: every top-level initializer must be a parsed
    # registration or the NULL terminator.
    unparsed, n_entries, n_parsed, n_term = _structural_check(live_src)
    if unparsed:
        sys.exit("error: %r has %d initializer(s) in the command table that "
                 "are neither a parsed registration nor the NULL terminator "
                 "(the table has %d top-level entries: %d parsed, %d "
                 "terminator). Unparsed registration(s), never examined by "
                 "this gate: %s. Extend _REGISTRATION in "
                 "tools/lint/scpi_nonquery_write.py."
                 % (scpi_c, len(unparsed), n_entries, n_parsed, n_term,
                    "; ".join(repr(u) for u in unparsed)))
    if not rows:
        sys.exit("error: %r parsed ZERO command registrations. The gate would "
                 "examine nothing and report a pass." % scpi_c)
    return rows


def _joined_literal(group):
    """The C value of one or more adjacent string literals."""
    return "".join(_ONE_LITERAL.findall(group))


# ---------------------------------------------------------------------------
# Small text helpers over cdef's compiler view (comments and literals blanked).
# ---------------------------------------------------------------------------
_WS = " \t\r\n\f\v"


def _match_paren(text, open_paren):
    """Index of the bracket closing the one at `open_paren` (or len)."""
    depth, i = 0, open_paren
    while i < len(text):
        if text[i] in "([{":
            depth += 1
        elif text[i] in ")]}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return i


def _split_top_level(text, seps=","):
    """`text` split on separators that are not inside brackets."""
    parts, depth, cur = [], 0, []
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch in seps and depth == 0:
            parts.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    parts.append("".join(cur))
    return parts


_ARG_STRIP = re.compile(r"^[\s&*()]*|[\s()]*$")
_CAST = re.compile(r"^\s*\([^()]*\)\s*")


def _clean_arg(arg):
    """An argument or right-hand side as the bare name it may be."""
    return _ARG_STRIP.sub("", _CAST.sub("", arg)).strip()


def _prev_index(text, i):
    i -= 1
    while i >= 0 and text[i] in _WS:
        i -= 1
    return i


def _parens_wrap(text, lv_start, closes):
    """True when the `closes` `)` that follow an lvalue starting at
    `lv_start` close `(`s that WRAP it -- `(fp) = W`, `((h.run)) = W` -- and
    not a call's argument list (`*Slot(fp) = W` stores to what Slot returns,
    #1462 r1). `closes == 0` is a plain store. Each wrapping `(` must come
    straight before the lvalue (or the previous `(`), and the text before the
    outermost one must not end a callee: a name, `)` or `]`. A control word
    (`if`, `return`, ...) is not a callee, and neither is the `)` that ends
    a control head: `if (1) (fp) = W;` stores to fp (#1462 r2)."""
    if closes == 0:
        return True
    p = lv_start
    for _ in range(closes):
        p = _prev_index(text, p)
        if p < 0 or text[p] != "(":
            return False
    q = _prev_index(text, p)
    if q < 0:
        return True
    if text[q] == ")":
        o = _open_paren_of(text, q)
        w = _prev_index(text, o) if o >= 0 else -1
        s = w
        while s >= 0 and (text[s].isalnum() or text[s] in "_$"):
            s -= 1
        return w >= 0 and text[s + 1:w + 1] in _CONTROL_HEADS
    if text[q] == "]":
        return False
    if text[q].isalnum() or text[q] in "_$":
        s = q
        while s >= 0 and (text[s].isalnum() or text[s] in "_$"):
            s -= 1
        return text[s + 1:q + 1] in _NOT_CALLEES
    return True


def _word_ending(text, end):
    s = end
    while s >= 0 and (text[s].isalnum() or text[s] in "_$"):
        s -= 1
    return text[s + 1:end + 1]


def _is_member(text, name_start):
    """True when the identifier at `name_start` follows `->` or `.`."""
    p = _prev_index(text, name_start)
    if p >= 1 and text[p] == ">" and text[p - 1] == "-":
        return True
    return p >= 0 and text[p] == "." and not text[max(0, p - 2):p + 1] == "..."


def _calls(body):
    """[(name, name_start, [arg text], is_member)] for every `name(`."""
    out = []
    for m in _DIRECT_CALL.finditer(body):
        open_paren = m.end() - 1
        close = _match_paren(body, open_paren)
        inner = body[open_paren + 1:close]
        args = _split_top_level(inner) if inner.strip() else []
        out.append((m.group(1), m.start(1), args, _is_member(body, m.start(1))))
    return out


def _mentions(text, names):
    return any(w in names for w in _IDENT.findall(text))


# ---------------------------------------------------------------------------
# Round 4: the INVERSION's text primitives.
#
# Rounds 2 and 3 each refused the call SHAPES an audit had reproduced, and
# each following audit found more (r2: 4, r3: 9 in 5 classes). So round 4
# stops enumerating shapes that are bad and enumerates the forms that are
# understood; every other form that can carry a context is refused. These
# helpers are what lets a body be read as a list of forms at all.
# ---------------------------------------------------------------------------
def _match_open(text, close):
    """Index of the bracket opening the one at `close` (or -1)."""
    depth, i = 0, close
    while i >= 0:
        if text[i] in ")]}":
            depth += 1
        elif text[i] in "([{":
            depth -= 1
            if depth == 0:
                return i
        i -= 1
    return -1


def _expr_end(text, i):
    """End of the expression starting at `i`: the first top-level `,` or
    `;`, or an unbalanced closing bracket."""
    depth = 0
    while i < len(text):
        c = text[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            if depth == 0:
                return i
            depth -= 1
        elif c in ",;" and depth == 0:
            return i
        i += 1
    return i


def _postfix_start(text, p):
    """Start of the postfix expression that ENDS at `p` -- `tbl[i].fn`,
    `get()`, `a->b[2]` -- walked back over brackets, names, `.` and `->`."""
    start = p + 1
    while p >= 0:
        c = text[p]
        if c in ")]":
            o = _match_open(text, p)
            if o < 0:
                break
            start, p = o, _prev_index(text, o)
            continue
        if c.isalnum() or c in "_$":
            s = p
            while s >= 0 and (text[s].isalnum() or text[s] in "_$"):
                s -= 1
            start, p = s + 1, _prev_index(text, s + 1)
            if p >= 0 and text[p] == ".":
                p = _prev_index(text, p)
                continue
            if p >= 1 and text[p] == ">" and text[p - 1] == "-":
                p = _prev_index(text, p - 1)
                continue
            break
        break
    return start


def _lvalue_base(text, eq):
    """The base name of the lvalue left of the `=` at `eq`: `alias` in
    `void *alias =`, `s` in `s.ctx[2] =`, `p` in `*p =`. None for a
    parenthesised declarator (`void (*fp)(...) =`), which declares a
    function pointer, not a context."""
    p = _prev_index(text, eq)
    base = None
    while p >= 0:
        c = text[p]
        if c == "]":
            o = _match_open(text, p)
            if o < 0:
                return base
            p = _prev_index(text, o)
            continue
        if c.isalnum() or c in "_$":
            s = p
            while s >= 0 and (text[s].isalnum() or text[s] in "_$"):
                s -= 1
            base = text[s + 1:p + 1]
            p = _prev_index(text, s + 1)
            if p >= 0 and text[p] == ".":
                p = _prev_index(text, p)
                continue
            if p >= 1 and text[p] == ">" and text[p - 1] == "-":
                p = _prev_index(text, p - 1)
                continue
            return base
        return base
    return base


_ASSIGN_OP = re.compile(r"(?<![=!<>+\-*/%&|^])=(?!=)")


def _assignments(body):
    """[(lvalue base, right-hand side)] for every plain `=` in `body` --
    assignments, declarations' initialisers, designated initialisers."""
    out = []
    for m in _ASSIGN_OP.finditer(body):
        base = _lvalue_base(body, m.start())
        if base:
            out.append((base, body[m.end():_expr_end(body, m.end())]))
    return out


_DECL_INTRO = frozenset(("struct", "union", "enum"))


def _is_type_expr(inner, is_type):
    """True when a parenthesised group is a TYPE -- `(uint8_t)`, `(const
    char *)`, `(void (*)(scpi_t *))`, `(struct foo *)` -- i.e. a cast."""
    if re.search(r"[^\w\s*()\[\],]", inner):
        return False
    # `(NAME *)` cannot be an expression (`a *` has no right operand), so it
    # is a cast even when NAME is a type from a directory this graph does
    # not index (`config/`'s Harmony typedefs).
    if re.match(r"\s*(?:(?:const|volatile|struct|union|enum)\s+)*"
                r"[A-Za-z_]\w*(?:\s*\*|\s+const\b|\s+volatile\b)*\s*\*\s*\Z",
                inner):
        return True
    words = _IDENT.findall(inner)
    if not words:
        return False
    for k, w in enumerate(words):
        if not (w in _C_TYPE_WORDS or is_type(w)
                or (k and words[k - 1] in _DECL_INTRO)):
            return False
    return True


def _computed_calls(body, is_type):
    """[(callee start, callee text, [arg text])] for every call whose
    callee is NOT a plain name (round 4): `hooks[0](ctx)`, `hooks[i](ctx)`,
    `get()(ctx)`, `(a ? f : g)(ctx)`, `((cb_t)fp)(ctx)`.

    A `(` after `]` is always a call. A `(` after `)` is a call unless the
    group before it is a cast (`(uint8_t)(x)`), a statement's condition
    (`if (a) (void)x`), an operator's operand (`sizeof (x)`), or a
    declarator (`void (*fp)(scpi_t *)`). `(f)(x)` and `(*f)(x)` never get
    here: `normalise_callees` has already made them `f(x)`.
    """
    out = []
    i = body.find("(")
    while i >= 0:
        p = _prev_index(body, i)
        computed = False
        if p >= 0 and body[p] == "]":
            computed = True
        elif p >= 0 and body[p] == ")":
            o = _match_open(body, p)
            if o >= 0:
                inner = body[o + 1:p]
                if _starts_expression(body, o):
                    computed = not _is_type_expr(inner, is_type)
                else:
                    q = _prev_index(body, o)
                    if q >= 0 and body[q] == ")" and _is_type_expr(
                            body[_match_open(body, q) + 1:q], is_type):
                        # `(void)(T *)(x)`: after a cast, a group is an
                        # operand -- a cast again, or a computed callee.
                        computed = not _is_type_expr(inner, is_type)
                    elif q >= 0 and body[q] in ")]":
                        computed = True          # `f()()`, `a[0]()()`
                    elif q >= 0 and (body[q].isalnum() or body[q] in "_$"):
                        w = _word_ending(body, q)
                        k = _prev_index(body, q - len(w) + 1)
                        before = _word_ending(body, k) if k >= 0 else ""
                        computed = not (
                            w in _COND_KEYWORDS or w in _NOT_CALLEES
                            or w in _C_TYPE_WORDS or is_type(w)
                            or before in _DECL_INTRO)
        if computed:
            close = _match_paren(body, i)
            inner = body[i + 1:close]
            start = _postfix_start(body, p)
            out.append((start, body[start:p + 1],
                        _split_top_level(inner) if inner.strip() else []))
        i = body.find("(", i + 1)
    return out


# A parenthesised callee: `(f)`, `(*f)`, `(s->cb)`, the inner layer of `((f))`.
_PAREN_NAME = re.compile(
    r"\(\s*\**\s*([A-Za-z_]\w*(?:\s*(?:->|\.)\s*[A-Za-z_]\w*)*)\s*\)")
# A `(` after one of these starts a new expression, so a following `(f)` is
# not an argument list.
_EXPR_KEYWORDS = frozenset(("return", "case", "else", "do"))
_COND_KEYWORDS = frozenset(("if", "while", "for", "switch"))


def _starts_expression(text, open_paren):
    """True when the `(` at `open_paren` cannot be a call's argument list or
    a subscript's continuation -- i.e. `(f)` there is an operand."""
    p = _prev_index(text, open_paren)
    if p < 0:
        return True
    c = text[p]
    if c.isalnum() or c in "_$":
        return _word_ending(text, p) in _EXPR_KEYWORDS
    if c == ")":
        # `if (x) (f)(ctx);` -- the `)` closes a statement's condition.
        depth, i = 0, p
        while i >= 0:
            if text[i] == ")":
                depth += 1
            elif text[i] == "(":
                depth -= 1
                if depth == 0:
                    break
            i -= 1
        q = _prev_index(text, i)
        return q >= 0 and _word_ending(text, q) in _COND_KEYWORDS
    return c != "]"


def normalise_callees(code, is_type):
    """`(f)(x)`, `(*f)(x)`, `((f))(x)` -> `f(x)`, LENGTH kept (round 3).

    Only the wrapping punctuation is blanked, so offsets still map to
    physical lines. A cast -- `(uint32_t)(x)`, any name `is_type` accepts --
    is left alone, and so is `g(x)(y)`'s own argument list. Repeated to a
    fixed point, so `((f))` loses one layer per pass.
    """
    while True:
        changed = [False]

        def repl(m):
            s, inner = m.string, m.group(1)
            if not _starts_expression(s, m.start()):
                return m.group(0)
            q = m.end()
            while q < len(s) and s[q] in _WS:
                q += 1
            if q >= len(s) or s[q] not in "()":
                return m.group(0)
            if s[q] == "(" and "->" not in inner and "." not in inner \
                    and is_type(inner):
                return m.group(0)
            changed[0] = True
            g, a, b = m.group(0), m.start(1) - m.start(), m.end(1) - m.start()
            return " " * a + g[a:b] + " " * (len(g) - b)

        code = _PAREN_NAME.sub(repl, code)
        if not changed[0]:
            return code


_TYPEDEF = re.compile(r"\btypedef\b")
_FN_TYPEDEF = re.compile(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)")


def _typedef_names(code):
    """Names a `typedef` introduces, so a cast to one is not a callee."""
    names = set()
    for m in _TYPEDEF.finditer(code):
        depth, i = 0, m.end()
        while i < len(code):
            c = code[i]
            if c in "([{":
                depth += 1
            elif c in ")]}":
                depth -= 1
            elif c == ";" and depth <= 0:
                break
            i += 1
        decl = code[m.end():i]
        fn = _FN_TYPEDEF.search(decl)
        if fn:
            names.add(fn.group(1))
            continue
        flat, depth = [], 0
        for c in decl:
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
            elif depth == 0:
                flat.append(c)
        for part in _split_top_level("".join(flat)):
            ids = _IDENT.findall(re.sub(r"\[[^\]]*\]", " ", part))
            if ids:
                names.add(ids[-1])
    return names


def _param_names(text):
    """Positional parameter names from a parameter list's text; None where a
    slot has no name. `...` is `__VA_ARGS__`, so a macro's variadic tail and
    a function's line up the same way."""
    if text is None:
        return []
    out = []
    for part in _split_top_level(text):
        s = part.strip()
        if not s or s == "void":
            continue
        if s.endswith("..."):
            out.append(s[:-3].strip() or "__VA_ARGS__")
            continue
        fn = _FN_TYPEDEF.search(s)
        if fn:
            out.append(fn.group(1))
            continue
        ids = _IDENT.findall(re.sub(r"\[[^\]]*\]", " ", s))
        out.append(ids[-1] if ids else None)
    return out


def _param_bounds(code, brace):
    """[(start, end)] offsets into `code` of the text inside every `[...]`
    of the parameter list the body opening at `brace` follows, nested
    brackets included. `code` keeps `compiler_view` offsets, so the list
    `parameters_before` returns is found at the same place in it.

    EVERY bound, at any depth: `char (a[...])` groups an evaluated one, and
    telling that from a nested declarator's unevaluated bound needs a
    declarator model. The cost of reading too many is carried by the
    callers: see the bound note in build() (#1462 r3)."""
    params = parameters_before(code, brace)
    if not params or "[" not in params:
        return []
    base = code.rfind(params, 0, brace)
    if base < 0:
        return []
    out, i = [], 0
    while True:
        i = params.find("[", i)
        if i < 0:
            return out
        close = _match_paren(params, i)
        if close > i + 1:
            out.append((base + i + 1, base + close))
        i = close + 1


_DEFINE = re.compile(
    r"(?m)^[ \t]*(?:#|%:)[ \t]*define[ \t]+([A-Za-z_]\w*)(\(([^()]*)\))?(.*)$")


# ---------------------------------------------------------------------------
# The call graph over our sources and libscpi's.
# ---------------------------------------------------------------------------
def _walk(base_dir, exclude):
    out = []
    for base, dirs, files in os.walk(base_dir):
        dirs[:] = [d for d in dirs if d not in exclude]
        for f in sorted(files):
            if f.endswith(".c") or f.endswith(".h"):
                out.append(os.path.join(base, f))
    return out


def source_files(root):
    """Every `.c` AND `.h` of ours under `root`, excluding the vendored trees.

    ⛔ HEADERS ARE NOT OPTIONAL (audit r1). A `.c`-only sweep made every
    header-defined helper a silent LEAF, and live non-query callbacks already
    reach into `SCPIInterface.h` -- `SCPI_RejectCfgClaim`,
    `SCPI_OptionalParamInt32`. A write behind one of those would have passed
    the gate, which is the failure direction that matters: silence.
    """
    out = []
    for path in _walk(root, _EXCLUDED):
        rel = os.path.relpath(os.path.dirname(path), root).replace(os.sep, "/")
        if any(part in _EXCLUDED for part in rel.split("/")):
            continue
        out.append(path)
    return sorted(out)


def libscpi_files(root):
    """libscpi's sources and public headers: the graph's second layer."""
    out = []
    for d in _LIBSCPI_DIRS:
        p = os.path.join(root, d)
        if os.path.isdir(p):
            out.extend(os.path.join(p, f) for f in sorted(os.listdir(p))
                       if f.endswith(".c") or f.endswith(".h"))
    return out


def _is_libscpi(relpath):
    return relpath.startswith(_LIBSCPI)


def _pick(cands, from_file):
    """`Graph.resolve_all`'s layer rule over a candidate list."""
    local = [n for n in cands if n[0] == from_file]
    if local:
        return local
    if _is_libscpi(from_file):
        return [n for n in cands if _is_libscpi(n[0])]
    ours = [n for n in cands if not _is_libscpi(n[0])]
    return ours if ours else cands       # [] = no source anywhere


_INIT_NEUTRAL = frozenset(("NULL", "true", "false", "TRUE", "FALSE"))
# A numeric literal, or a string/char literal (blanked to quotes and spaces in
# the compiler view): never a function.
_CONSTANT = re.compile(r"\A(?:[-+~]?\s*(?:0[xX][0-9a-fA-F]+|\d[\w.]*)"
                       r"|[\"'][\s\"']*)\Z")


def _positional(text, open_brace, is_type):
    """True when the brace initialiser at `open_brace` has a POSITIONAL
    element that could be a function -- one naming anything other than
    NULL or a type. `{0}`, `{ NULL }` and `{ .run = X }` are not; `{ Writer
    }`, `{ { Writer } }`, `{ [0] = Writer }` and `{ .h = { Writer } }` are.
    A member-designated value is checked by the member-store rule; nested
    braces are checked here, recursively."""
    close = _match_paren(text, open_brace)
    for el in _split_top_level(text[open_brace + 1:close]):
        s = el.strip()
        if not s:
            continue
        d = re.match(r"(?:\s*(?:\.\s*[A-Za-z_]\w*|\[[^\]]*\]))+\s*=(?!=)", s)
        if d:
            member_designated = "." in re.sub(r"\[[^\]]*\]", "", s[:d.end()])
            s = s[d.end():].strip()
            if member_designated and not s.startswith("{"):
                continue
        if s.startswith("{"):
            if _positional(s, 0, is_type):
                return True
            continue
        words = [w for w in _IDENT.findall(s) if not (
            w in _INIT_NEUTRAL or w in _C_TYPE_WORDS or is_type(w))]
        if words:
            return True
    return False


class Graph(object):
    """Function and macro bodies, call edges and sink ownership."""

    def __init__(self):
        self.bodies = {}        # node -> body text (callees normalised)
        self.segments = {}      # node -> [(relpath, joined offset, length)]
        self.bound_spans = {}   # node -> [(start, end)] of parameter bounds
        self.params = {}        # node -> positional parameter names
        self.ctx_decl = {}      # node -> names declared `scpi_t` in it
        self.macros = set()
        self.views = {}         # relpath -> cdef view
        self.by_name = {}       # name -> [ (relpath, name) ]
        self.file_code = {}     # relpath -> whole-file compiler view
        self.by_member = {}     # member name -> {(relpath, name)}
        self.writes = set()     # nodes with a DIRECT sink
        self.refusals = []      # unresolvable indirection, as messages
        self.types = set(_C_TYPE_WORDS)
        self.ctx_globals = set()
        self.cuts = set()       # (relpath, function, callee) not followed
        self._edges = {}

    # -- building ----------------------------------------------------------
    def add_file(self, relpath, src):
        """Phase 1: read the file. Raises what `compiler_view` raises."""
        view = compiler_view(src)
        self.views[relpath] = view
        self.types.update(_typedef_names(view.code))
        self.ctx_globals.update(_file_scope_ctx(view))

    def build(self):
        """Phase 2, once every file is read: types are known, so a cast can
        be told from a parenthesised callee."""
        for relpath, view in self.views.items():
            code = normalise_callees(view.code, self.is_type)
            self.file_code[relpath] = code
            for name, start, end in view.spans:
                params = parameters_before(view.code, start)
                ctx = set(_CTX_DECL.findall((params or "") + " "
                                            + code[start:end]))
                self._add(relpath, name, code[start:end], start,
                          _param_names(params), ctx)
                # #1352 (from #1277): a parameter's array bound is an
                # expression evaluated on entry (`char a[scpi_printf(...)]`),
                # so each one is read as more of the body -- for its CALLS.
                # A store found in a bound never resolves a pointer
                # (pointer_targets): `sizeof(hook = Quiet)` and a nested
                # declarator's bound are never evaluated (#1462 r2, r3). An
                # unevaluated CALL there is still read, a loud false RED.
                for b0, b1 in _param_bounds(code, start):
                    self._add(relpath, name, code[b0:b1], b0,
                              _param_names(params), ctx, bound=True)
            for m in _DEFINE.finditer(view.matchmask):
                body = normalise_callees(m.group(4), self.is_type)
                params = (_param_names(m.group(3))
                          if m.group(2) is not None else [])
                self._add(relpath, m.group(1), body, m.start(4), params, set())
                self.macros.add((relpath, m.group(1)))
        for relpath, code in self.file_code.items():
            for m in _MEMBER_ASSIGN.finditer(code):
                member, target = m.group(1), m.group(3)
                closes = m.group(2).count(")")
                if closes and not _parens_wrap(
                        code, _postfix_start(code, m.end(1) - 1), closes):
                    continue
                for node in self.resolve_all(target, relpath):
                    self.by_member.setdefault(member, set()).add(node)
        for node, body in self.bodies.items():
            if _SINK.search(body):
                self.writes.add(node)

    def _add(self, relpath, name, body, start, params, ctx, bound=False):
        node = (relpath, name)
        # A name defined twice in one file (an #if/#else pair) keeps BOTH
        # bodies, so neither is silently dropped. They are joined by a `;`
        # (r4): run together, `isfinite(n)` + `((n) == (n))` read as one
        # call through `isfinite(n)`, and `foo` + `(x)` as a call of foo.
        if node in self.bodies:
            body, start = ";" + body, start - 1
        at = len(self.bodies.get(node, ""))
        self.bodies[node] = self.bodies.get(node, "") + body
        if bound:
            self.bound_spans.setdefault(node, []).append(
                (at, len(self.bodies[node])))
        self.segments.setdefault(node, []).append((relpath, start, len(body)))
        if node not in self.params or len(params) > len(self.params[node]):
            self.params[node] = params
        self.ctx_decl.setdefault(node, set()).update(ctx)
        if node not in self.by_name.setdefault(name, []):
            self.by_name[name].append(node)

    def is_type(self, name):
        return name in self.types or name.endswith("_t")

    def line_of(self, node, pos):
        """Physical line of offset `pos` into `node`'s body."""
        for relpath, start, length in self.segments[node]:
            if pos < length:
                return self.views[relpath].line(start + pos)
            pos -= length
        return 0

    # -- resolution --------------------------------------------------------
    def resolve_all(self, name, from_file):
        """Every node a call to `name` from `from_file` could reach.

        Same-file first: a `static` definition is file-local, so a local one
        is the only candidate. Otherwise EVERY definition of the name, not
        one guessed winner. This repo really does define one name in several
        files on purpose -- `NqBoardConfig_Get` in NQ1/NQ2/NQ3BoardConfig.c,
        one per build variant -- and `wifi_tcp_server_WriteBuffer` has an
        `_mutex_example` twin. Picking one would be a coin flip whose wrong
        side is a MISSED write, and refusing would fail the gate on a
        perfectly ordinary pattern. Taking all of them is sound in the safe
        direction: if any candidate writes, the caller is reported.

        Across LAYERS (round 3): libscpi calls resolve inside libscpi only
        (it does not call our code by name); our calls prefer our own
        definition and fall back to libscpi's.
        """
        return _pick(self.by_name.get(name, []), from_file)

    def resolve_macros(self, name, from_file):
        """The MACRO definitions a use of `name` from `from_file` expands."""
        return _pick([n for n in self.by_name.get(name, [])
                      if n in self.macros], from_file)

    def macro_uses(self, node):
        """Macros `node` names, called or NOT (round 4).

        `AUDIT_ACK;` and `REPLY;` expand in place exactly like `REPLY(...)`
        does, but no `(` follows them, so the call rule never saw them and a
        writing object-like macro was a silent leaf in a function body
        (audit r3, findings 0 and 5). Following them is the one case where
        following beats refusing: the body is right here, and a macro that
        names another macro is followed again, transitively, by the
        macro-body rule in `edges`."""
        relpath, fn = node
        out = set()
        for word in set(_IDENT.findall(self.bodies.get(node, ""))):
            if word != fn:
                out.update(self.resolve_macros(word, relpath))
        out.discard(node)
        return out

    def edges(self, node):
        """Callees of `node`: direct calls, function-pointer arguments, calls
        through a member whose assignments we could find, the targets of a
        local function pointer, every macro it names (round 4), and -- in a
        macro -- any function it names. Declared cuts (`set_cuts`) are not
        followed."""
        if node in self._edges:
            return self._edges[node]
        body = self.bodies.get(node, "")
        relpath, fn = node
        out = set()
        for name, _, _, _ in _calls(body):
            if (relpath, fn, name) not in self.cuts:
                out.update(self.resolve_all(name, relpath))
        for name in _pointer_arguments(body, self.by_name):
            out.update(self.resolve_all(name, relpath))
        for m in _MEMBER_CALL.finditer(body):
            if (relpath, fn, m.group(1)) not in self.cuts:
                out.update(self.by_member.get(m.group(1), ()))
        out.update(self.macro_uses(node))
        if node in self.macros:
            for word in _IDENT.findall(body):
                if word in self.by_name and word != fn:
                    out.update(self.resolve_all(word, relpath))
        for name, _, _, member in _calls(body):
            if member or name in _NOT_CALLEES or self.resolve_all(name, relpath):
                continue
            targets, _ = self.pointer_targets(node, name)
            out.update(targets)
        out.discard(node)
        self._edges[node] = out
        return out

    def unresolved_members(self, node):
        """Member calls in `node` whose every value is not accounted for
        (`member_why`)."""
        out = set()
        for m in _MEMBER_CALL.finditer(self.bodies.get(node, "")):
            member = m.group(1)
            if member != "write" and self.member_why(member):
                out.add(member)
        return out

    # -- member completeness (round 4) --------------------------------------
    def _texts(self):
        """(relpath, text) for every file view and every macro body: where a
        member can be assigned or a struct initialised."""
        for relpath, code in self.file_code.items():
            yield relpath, code
        for node in self.macros:
            yield node[0], self.bodies.get(node, "")

    def member_why(self, member, _seen=None):
        """None when EVERY value member `member` can hold is a function this
        graph names; otherwise why not (round 4).

        Round 3 counted a member resolved once ANY assignment to its name
        was found, so `{ .run = Quiet }` in one place certified
        `loud.run(context)` where `loud = { Writer }` (audit r3, findings 2
        and 7). Now each of these makes it incomplete:

        * an assignment or designated initialiser whose value is not NULL, 0,
          a sink, a known function, or another member that is itself
          complete (`.active = ctx.nextState`);
        * the member's ADDRESS taken (`&s.run`), since a store through it is
          invisible;
        * no struct or union in the scan set declaring it -- then its
          initialisers cannot be found;
        * a POSITIONAL initialiser (`{ Writer }`, brace-elided or nested) of
          any type that declares it or embeds one that does, or a compound
          literal of one.
        """
        cache = self.__dict__.setdefault("_member_cache", {})
        if member in cache:
            return cache[member]
        seen = set(_seen or ())
        if member in seen:
            return None                  # a cycle adds no new value
        seen.add(member)
        why = self._member_why(member, seen)
        if _seen is None:
            cache[member] = why
        return why

    def _member_why(self, member, seen):
        esc = re.escape(member)
        store = re.compile(r"(?:->|\.)\s*" + esc + r"\s*=(?!=)")
        addr = re.compile(r"(?<!&)&(?!&)[^;,(){}=&|]*?(?:->|\.)\s*" + esc
                          + r"\b(?!\s*\()")
        for relpath, text in self._texts():
            for m in store.finditer(text):
                rhs = text[m.end():_expr_end(text, m.end())]
                arms = _split_top_level(rhs, "?:")
                for arm in (arms[1:] if len(arms) > 1 else arms):
                    c = _clean_arg(arm)
                    # A constant cannot be a function, so it adds no target
                    # (only 0 converts to a pointer, but any constant of a
                    # SAME-NAMED data member elsewhere is equally inert).
                    if c in _INIT_NEUTRAL or _CONSTANT.match(c) \
                            or _SINK_NAME.match(c) or c in self.by_name:
                        continue
                    via = re.search(r"(?:->|\.)\s*([A-Za-z_]\w*)\Z", c)
                    if via and not self.member_why(via.group(1), seen):
                        continue
                    return ("%s assigns it %r, which is not a function this "
                            "checker can name" % (relpath, c.strip()))
            if addr.search(text):
                return "%s takes its address" % relpath
        types = self._types_declaring(member)
        if not types:
            return "no struct or union in the scan set declares it"
        hit = self._positional_init(types)
        if hit:
            return hit
        return None

    def _struct_bodies(self):
        """[(relpath, names, body)] for every struct/union definition: its
        tag and every typedef name for it."""
        if hasattr(self, "_structs"):
            return self._structs
        out = []
        head = re.compile(r"\b(?:struct|union)\s*([A-Za-z_]\w*)?\s*\{")
        alias = re.compile(r"\btypedef\s+(?:struct|union)\s+([A-Za-z_]\w*)"
                           r"\s+([^;{}]*);")
        aliases = {}
        for relpath, code in self.file_code.items():
            for m in alias.finditer(code):
                for part in _split_top_level(m.group(2)):
                    ids = _IDENT.findall(part)
                    if ids:
                        aliases.setdefault(m.group(1), set()).add(ids[-1])
        for relpath, code in self.file_code.items():
            for m in head.finditer(code):
                close = _match_paren(code, m.end() - 1)
                names = {m.group(1)} if m.group(1) else set()
                k = _prev_index(code, m.start())
                if k >= 0 and _word_ending(code, k) == "typedef":
                    semi = code.find(";", close)
                    for part in _split_top_level(
                            code[close + 1:semi if semi > 0 else len(code)]):
                        ids = _IDENT.findall(part)
                        if ids:
                            names.add(ids[-1])
                for n in list(names):
                    names |= aliases.get(n, set())
                out.append((relpath, names, code[m.end():close]))
        self._structs = out
        return out

    def _types_declaring(self, member):
        """Every type name that declares `member`, or embeds (by value) a
        type that does, to a fixed point."""
        decl = re.compile(r"\(\s*\*\s*" + re.escape(member) + r"\s*\)|\b"
                          + re.escape(member) + r"\s*[;,\[:]")
        structs = self._struct_bodies()
        types = set()
        for _, names, body in structs:
            if decl.search(body):
                types |= names
        changed = True
        while changed:
            changed = False
            for _, names, body in structs:
                if names <= types:
                    continue
                for t in types:
                    if re.search(r"\b" + re.escape(t) + r"\b\s+[A-Za-z_]",
                                 body):
                        types |= names
                        changed = True
                        break
        return types

    def _positional_init(self, types):
        """Where a positional initialiser of one of `types` is, or None."""
        names = "|".join(re.escape(t) for t in sorted(types))
        decl = re.compile(r"\b(?:" + names + r")\b")
        lit = re.compile(r"\(\s*(?:(?:struct|union)\s+)?(?:" + names
                         + r")\s*\)\s*\{")
        for relpath, text in self._texts():
            for m in lit.finditer(text):
                if _positional(text, m.end() - 1, self.is_type):
                    return "%s has a positional compound literal of it" % relpath
            for m in decl.finditer(text):
                # The declaration this type name heads: up to `=` then `{`.
                j = m.end()
                while j < len(text) and text[j] not in "=;{}()":
                    j += 1
                if j >= len(text) or text[j] != "=":
                    continue
                k = j + 1
                while k < len(text) and text[k] in _WS:
                    k += 1
                if k < len(text) and text[k] == "{" and _positional(
                        text, k, self.is_type):
                    line = (self.views[relpath].line(m.start())
                            if text is self.file_code.get(relpath) else 0)
                    return ("%s:%d initialises it POSITIONALLY, so which "
                            "function lands in which member is not named"
                            % (relpath, line))
        return None

    def pointer_targets(self, node, name):
        """-> (targets, complete) for a LOCAL function pointer `name` in
        `node`: the functions its assignments name, and whether EVERY
        assignment named one. No assignment, or its address escaping
        (`&name`), is incomplete."""
        body = self.bodies.get(node, "")
        esc = re.escape(name)
        spans = self.bound_spans.get(node, ())
        rhs, certify = [], True
        # #1352 (from #1277): `(fp) = Writer;` and `((fp)) = ...` store too,
        # but only where the `)`s wrap `fp` itself: in `*Slot(fp) = Quiet;`
        # the store is to what Slot returns, and `fp` is unchanged (#1462 r1).
        for m in re.finditer(r"(?<![\w.>$])" + esc + r"((?:\s*\))*)\s*=(?!=)",
                             body):
            closes = m.group(1).count(")")
            if not _parens_wrap(body, m.start(), closes):
                continue
            if any(a <= m.start() < b for a, b in spans):
                # In a parameter bound: maybe never evaluated (r2, r3).
                certify = False
                continue
            if closes:
                # A parenthesised store `(fp) = X;` is SEEN but never
                # certifies: the pointer is incomplete, so the call is
                # REFUSED (main missed it silently). Resolving it needs to
                # know which `fp` is in scope -- a file-scope pointer with a
                # store in a dead branch (`if (0) { (hook) = Quiet; }`) must
                # not certify, and telling a local from a shadowed or
                # unrelated declaration needs a scope model (#1462 r2-r4).
                # A legitimate parenthesised store is therefore a loud
                # false RED, accepted as such.
                certify = False
                continue
            rhs.append(body[m.end():])
        for m in re.finditer(r"\(\s*\*\s*" + esc + r"\s*\)\s*\(", body):
            close = _match_paren(body, m.end() - 1)
            after = re.match(r"\s*=(?!=)", body[close + 1:])
            if after:
                rhs.append(body[close + 1 + after.end():])
        targets, complete = set(), bool(rhs) and certify
        if re.search(r"&\s*" + esc + r"\b", body):
            complete = False
        for text in rhs:
            expr = _split_top_level(_split_top_level(text, ";")[0])[0]
            arms = _split_top_level(expr, "?:")
            for arm in (arms[1:] if len(arms) > 1 else arms):
                c = _clean_arg(arm)
                if c in ("NULL", "0") or _SINK_NAME.match(c):
                    continue
                if c in self.by_name:
                    targets.update(self.resolve_all(c, node[0]))
                else:
                    complete = False
        return targets, complete

    def param_call_ok(self, node, name):
        """-> (ok, why) for a call through PARAMETER `name` of `node`: every
        call site of `node` must pass, in that slot, a function this graph
        knows (or NULL), and `node` must never be referenced other than by a
        call -- otherwise some call site is invisible."""
        k = self.params[node].index(name)
        fname = node[1]
        bare = re.compile(r"\b" + re.escape(fname) + r"\b(?!\s*\()")
        for relpath, code in self.file_code.items():
            if bare.search(code):
                return False, ("%s() is referenced without being called in "
                               "%s, so not every call site is visible"
                               % (fname, relpath))
        sites = 0
        for caller, body in self.bodies.items():
            if bare.search(body):
                return False, ("%s() is referenced without being called in "
                               "%s()" % (fname, caller[1]))
            for cname, _, args, member in _calls(body):
                if cname != fname or member or node not in \
                        self.resolve_all(cname, caller[0]):
                    continue
                sites += 1
                arg = _clean_arg(args[k]) if k < len(args) else ""
                if not (arg in ("NULL", "0") or arg in self.by_name
                        or _SINK_NAME.match(arg)):
                    return False, ("%s() passes %r as %r, which is not a "
                                   "function this graph knows"
                                   % (caller[1], arg, name))
        if not sites:
            return False, "no call site of %s() was found" % fname
        return True, None

    def set_cuts(self, declared):
        """Validate declared indirections; keep the ones that may CUT an edge.

        -> problems. A member call whose target no assignment names is
        declarable (r2: nothing to follow). A RESOLVABLE member may be cut
        only at a libscpi call site (the `->error` route to `**ERROR`); in
        our code it is followed, and declaring it is refused. A direct call
        may be cut only when it resolves solely to a libscpi parser entry
        point (`_DISPATCHERS`). Anything else is refused, so the list can
        never be used to cut an ordinary writer out of the graph.
        """
        problems = []
        for relpath, fn, callee in sorted(declared):
            node = (relpath, fn)
            body = self.bodies.get(node)
            if body is None:
                continue                 # stale: reported by the caller
            members = {m.group(1) for m in _MEMBER_CALL.finditer(body)}
            if callee in members:
                if _is_libscpi(relpath):
                    self.cuts.add((relpath, fn, callee))
                elif self.member_why(callee):
                    # r4: declared, NOT cut -- a member not every value of
                    # which is named still has its named targets followed.
                    pass
                else:
                    problems.append(
                        "%s: %s() calls through member %r, which IS "
                        "resolvable (an assignment names its targets) and so "
                        "is followed. Only a libscpi call site may declare a "
                        "resolvable member; remove the line."
                        % (relpath, fn, callee))
                continue
            direct = [n for n, _, _, member in _calls(body)
                      if n == callee and not member]
            targets = self.resolve_all(callee, relpath) if direct else []
            if targets and all(_is_libscpi(t[0]) and t[1] in _DISPATCHERS
                                for t in targets):
                self.cuts.add((relpath, fn, callee))
            elif direct:
                problems.append(
                    "%s: %s() calls %s(), which may not be declared: only a "
                    "call into libscpi's parser entry points (%s) can be cut "
                    "from the graph." % (relpath, fn, callee,
                                         ", ".join(_DISPATCHERS)))
        return problems


def _file_scope_ctx(view):
    """Names declared `scpi_t` OUTSIDE every function body and parameter
    list -- a global or a struct member such as `scpiContext`."""
    code = view.code
    depth, paren = [0] * (len(code) + 1), 0
    for i, c in enumerate(code):
        if c == "(":
            paren += 1
        elif c == ")":
            paren -= 1
        depth[i] = paren
    out = set()
    for m in _CTX_DECL.finditer(code):
        j = m.start(1)
        if depth[j] == 0 and not any(s <= j < e for _, s, e in view.spans):
            out.add(m.group(1))
    return out


def _pointer_arguments(body, by_name):
    """Known function names passed as ARGUMENTS, not called.

    This is the hole that makes a miss a false negative: a callback handed to
    a runner is invoked, but no `(` follows its name at the pass site.
    """
    found = set()
    for _, _, args, _ in _calls(body):
        for arg in args:
            cleaned = _clean_arg(arg)
            if cleaned in by_name:
                found.add(cleaned)
    return found


def _require_scan_set(files, root):
    """Refuse a scan set that cannot contain the subject.

    Treating an unresolved callee as a leaf is sound ONLY while every one of
    our own sources is present. An empty or truncated set would report a
    clean pass having examined nothing.
    """
    problems = []
    if not files:
        problems.append("the scan set is EMPTY: no .c files under %r" % root)
    rels = {os.path.relpath(f, root).replace(os.sep, "/") for f in files}
    need = {"services/SCPI/SCPIInterface.c", "services/SCPI/SCPIStorageSD.c"}
    missing = sorted(need - rels)
    if missing:
        problems.append("the scan set is missing %s, so a callback defined "
                        "there would resolve to nothing and read as silent"
                        % ", ".join(missing))
    return problems


# ---------------------------------------------------------------------------
# The check.
# ---------------------------------------------------------------------------
def _context_names(g, examined):
    """node -> the identifiers that carry a context inside it.

    Its own `scpi_t` declarations, every file-scope one, and -- to a fixed
    point -- each parameter some examined caller binds to an argument that
    carries a context. The binding is what follows a context into a macro
    (`REPLY(context, ...)` binds REPLY's first parameter) or into a helper
    that took it as `void *`.

    Round 4 adds two more routes, both to the same fixed point:

    * ALIASES. An lvalue assigned or initialised from the context ITSELF --
      a name, or a member/element chain ending in one, under any casts,
      `&`, `*` or `?:` arm -- carries it too: `void *alias = context;`,
      then `c2 = c1;` with `c1 = context;` later in the body (the order
      does not matter -- this is flow-insensitive). Audit r3 findings 3 and
      8 passed `alias` to an unnamed callee and the refusal never fired.
      DATA read through the context (`n = context->idx`) is not an alias:
      measured on the real tree, treating it as one tainted every length
      and index in libscpi's parser and refused `strlen`/`memcpy` calls by
      the dozen. A function RETURNING its context argument is not followed
      either -- that is stated in the module docstring as a residual.
    * MACRO SCOPE. A macro expands in its user's scope, so it inherits every
      context name its user has, and a macro whose body names one that is
      not its own parameter is itself a carrier wherever it is used
      (`#define ALIAS context`). Its parameters are excluded because the
      ARGUMENT is what the caller's own check already sees.
    """
    ctx = {n: set(g.ctx_decl.get(n, ())) | g.ctx_globals for n in examined}
    changed = True
    while changed:
        changed = False
        for node in examined:
            body = g.bodies.get(node, "")
            for base, rhs in _assignments(body):
                if base not in ctx[node] and _is_context(rhs, ctx[node]):
                    ctx[node].add(base)
                    changed = True
            for macro in _macro_scope(g, node):
                if macro not in ctx:
                    continue
                if not ctx[node] <= ctx[macro]:
                    ctx[macro] |= ctx[node]
                    changed = True
                own = set(g.params.get(macro, ()))
                if macro[1] not in ctx[node] and _mentions(
                        g.bodies.get(macro, ""), ctx[macro] - own):
                    ctx[node].add(macro[1])
                    changed = True
            for name, _, args, member in _calls(body):
                if member or name in _NOT_CALLEES:
                    continue
                flags = [_mentions(a, ctx[node]) for a in args]
                if not any(flags):
                    continue
                for callee in g.resolve_all(name, node[0]):
                    if callee not in ctx:
                        continue
                    ps = g.params.get(callee, [])
                    for i, flag in enumerate(flags):
                        if not flag:
                            continue
                        p = ps[i] if i < len(ps) else (
                            ps[-1] if ps and ps[-1] == "__VA_ARGS__" else None)
                        if p and p not in ctx[callee]:
                            ctx[callee].add(p)
                            changed = True
    return ctx


_CHAIN = re.compile(r"[A-Za-z_]\w*(?:\s*(?:->|\.)\s*[A-Za-z_]\w*"
                    r"|\s*\[[^\]]*\])*\Z")


def _is_context(expr, names):
    """True when `expr` evaluates to a context (not to data read through
    one): some `?:` arm is, under casts, `&`, `*` and parentheses, a name
    or a member/element chain whose LAST name is in `names`."""
    arms = _split_top_level(expr, "?:")
    for arm in (arms[1:] if len(arms) > 1 else arms):
        c, prev = arm.strip(), None
        while c != prev:
            prev, c = c, _clean_arg(c)
        if _CHAIN.match(c):
            last = _IDENT.findall(re.sub(r"\[[^\]]*\]", " ", c))
            if last and last[-1] in names:
                return True
    return False


def _macro_scope(g, node):
    """The macros `node` expands -- called or named bare."""
    return {n for n in g.edges(node) if n in g.macros}


def _unnamed_context_calls(g, examined):
    """-> (declarable, refusals): calls in the closure that pass a context
    to a target this graph cannot name.

    `declarable` is {(file, line, callee)} for a name with no source in the
    scan set at all (the toolchain's `memset`) -- the only kind
    `scpi_nonquery_write-external.txt` may declare. A pointer this file
    could not resolve is a REFUSAL, not declarable: it is our own code, and
    it has to be made resolvable.
    """
    ctx = _context_names(g, examined)
    mentioned = set()
    for code in g.file_code.values():
        for m in re.finditer(r"\b([A-Za-z_]\w*)\b(?!\s*\()", code):
            mentioned.add(m.group(1))
    declarable, refusals = set(), []
    for node in sorted(examined):
        relpath, fn = node
        body = g.bodies.get(node, "")
        for name, pos, args, member in _calls(body):
            if (member or name in _NOT_CALLEES or name.startswith("__builtin_")
                    or _SINK_NAME.match(name) or g.is_type(name)
                    or g.resolve_all(name, relpath)
                    or (relpath, fn, name) in g.cuts):
                continue
            if not any(_mentions(a, ctx[node]) for a in args):
                continue
            line = g.line_of(node, pos)
            where = "%s:%d: %s()" % (relpath, line, fn)
            if name in g.params.get(node, []):
                ok, why = g.param_call_ok(node, name)
                if not ok:
                    refusals.append(
                        "%s calls through parameter %r with the context, and "
                        "its targets cannot all be named: %s. A write behind "
                        "it would be MISSED." % (where, name, why))
                continue
            targets, complete = g.pointer_targets(node, name)
            if complete:
                continue
            if targets or name in mentioned or re.search(
                    r"(?<![\w.>$])" + re.escape(name) + r"\s*=(?!=)", body):
                refusals.append(
                    "%s calls through %r with the context, and not every "
                    "value it can hold is a function this checker can name, "
                    "so a write behind it would be MISSED. Assign it only "
                    "named functions, or make the call direct." % (where, name))
                continue
            declarable.add((relpath, line, name))
        # r4: a callee that is not a name at all -- `hooks[0](ctx)`,
        # `hooks[i](ctx)`, `get()(ctx)` -- is never resolvable, so it is
        # REFUSED. No shape-specific follower: audit r3 findings 1 and 6
        # were this class, invisible to `_calls`. Refused whether or not an
        # argument carries the context, because the target can reach the
        # stream through a GLOBAL one (`gClient.scpiContext`) with no
        # argument at all; measured: the real tree has NO computed callee
        # anywhere, so this costs nothing.
        for pos, callee, args in _computed_calls(body, g.is_type):
            refusals.append(
                "%s:%d: %s() calls through the computed callee %r. A callee "
                "that is not a plain name cannot be resolved, so a write "
                "behind it would be MISSED. Call a named function instead."
                % (relpath, g.line_of(node, pos), fn,
                   " ".join(callee.split())))
    return declarable, refusals


def analyse(root, scpi_c, declared_indirect=frozenset()):
    """(findings, queries_that_write, refusals, stats).

    `findings` is [(pattern, callback, route)] for non-query commands that
    reach a sink; `route` names the first sink-owning function on the path.
    `declared_indirect` is the indirect list's keys, needed BEFORE the graph
    is walked because a valid declaration cuts an edge (`Graph.set_cuts`).
    """
    files = source_files(root)
    problems = _require_scan_set(files, root)
    if problems:
        return [], [], problems, {}
    lib = libscpi_files(root)

    g = Graph()
    for path in files + lib:
        rel = os.path.relpath(path, root).replace(os.sep, "/")
        with open(path, encoding="utf-8", errors="replace") as fh:
            try:
                g.add_file(rel, fh.read())
            except AmbiguousDefinition as exc:   # incl. cdef.UnreadDefinition
                g.refusals.append("%s: %s" % (rel, exc))
    g.build()
    g.refusals.extend(g.set_cuts(declared_indirect))

    # Fixed point over the edges. `route` records WHY a node is in the set, so
    # a finding can name the chain instead of asserting one.
    reaches = {n: n for n in g.writes}
    changed = True
    while changed:
        changed = False
        for node in list(g.bodies):
            if node in reaches:
                continue
            for callee in g.edges(node):
                if callee in reaches:
                    reaches[node] = reaches[callee]
                    changed = True
                    break

    rows = registered(scpi_c)
    findings, qwrites, unresolved = [], [], set()
    for pattern, cb in rows:
        nodes = g.by_name.get(cb, [])
        # ⛔ AN UNRESOLVED CALLBACK IS NOT A SILENT PASS (audit r1). This used
        # to `continue` here, so a registered callback whose definition is
        # outside the scan set was dropped and reported clean. Since round 3
        # libscpi's own table callbacks resolve (it is indexed), so a callback
        # landing here is defined NOWHERE we read -- and is refused unless
        # declared against a checked reason.
        # r8: a query is a pattern whose LAST character is '?' (libscpi
        # utils.c:522, matchCommand); `SYST:OPTIONAL[?]` is not one.
        if not nodes and not pattern.endswith("?"):
            unresolved.add((pattern, cb))
            continue
        hit = next((n for n in nodes if n in reaches), None)
        if hit is None:
            continue
        route = reaches[hit]
        where = "directly" if route == hit else "via %s" % route[1]
        if pattern.endswith("?"):
            qwrites.append((pattern, cb, where))
        else:
            findings.append((pattern, cb, where))

    # Refusals matter only where they could HIDE a write: inside the closure
    # a non-query callback can reach. Elsewhere an unresolved indirection
    # cannot change this gate's verdict, and refusing on it would be noise.
    examined = set()
    frontier = [n for p, cb in rows if not p.endswith("?")
                for n in g.by_name.get(cb, [])]
    while frontier:
        node = frontier.pop()
        if node in examined:
            continue
        examined.add(node)
        frontier.extend(g.edges(node))
    indirect = set()
    for node in sorted(examined):
        for member in g.unresolved_members(node):
            indirect.add((node[0], node[1], member))
    for cut in g.cuts:
        if cut[:2] in examined:
            indirect.add(cut)
    external, ctx_refusals = _unnamed_context_calls(g, examined)
    g.refusals.extend(ctx_refusals)

    stats = {"files": len(files), "libscpi_files": len(lib),
             "functions": len(g.bodies) - len(g.macros),
             "macros": len(g.macros), "registrations": len(rows),
             "non_query": sum(1 for p, _ in rows if not p.endswith("?")),
             "writers": len(g.writes), "examined": len(examined),
             "indirect": sorted(indirect), "unresolved": sorted(unresolved),
             "external": sorted(external)}
    return findings, qwrites, sorted(set(g.refusals)), stats


# ---------------------------------------------------------------------------
# Allowlist: shrink-only, and every entry carries the issue.
# ---------------------------------------------------------------------------
def read_allow(path):
    """{(pattern, callback)} -> note, plus parse problems."""
    allow, problems = {}, []
    if not os.path.exists(path):
        return allow, ["allowlist %r not found" % path]
    with open(path, encoding="utf-8") as fh:
        for n, line in enumerate(fh, 1):
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            parts = [p.strip() for p in s.split("\t") if p.strip()]
            if len(parts) != 3:
                problems.append("%s:%d: expected "
                                "'<pattern>\\t<callback>\\t#<issue>', got %r"
                                % (path, n, s))
                continue
            pattern, cb, note = parts
            if not re.match(r"^#\d+$", note):
                problems.append("%s:%d: third field must be the issue that "
                                "tracks the exemption, e.g. '#1274', got %r"
                                % (path, n, note))
                continue
            allow[(pattern, cb)] = note
    return allow, problems


def read_indirect(path):
    """{(file, function, callee)} -> note, plus parse problems.

    A call this checker does not follow is the only place a write can hide
    from it, so each one is declared here with the issue that tracks it:
    a member call no assignment explains (the CircularBuffer
    `process_callback`), libscpi's two `->error` calls (the `**ERROR` route,
    out of scope), and the transports' calls into libscpi's parser. Which of
    those may CUT a resolvable edge is decided by `Graph.set_cuts`, not
    here. The list is shrink-only like the other, so a NEW indirection
    inside the non-query closure fails the gate and has to be looked at by
    a person.
    """
    allow, problems = {}, []
    if not os.path.exists(path):
        return allow, ["indirection list %r not found" % path]
    with open(path, encoding="utf-8") as fh:
        for n, line in enumerate(fh, 1):
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            parts = [p.strip() for p in s.split("\t") if p.strip()]
            if len(parts) != 4:
                problems.append("%s:%d: expected '<file>\\t<function>\\t"
                                "<callee>\\t#<issue>', got %r" % (path, n, s))
                continue
            f, fn, member, note = parts
            if not re.match(r"^#\d+$", note):
                problems.append("%s:%d: fourth field must be the issue that "
                                "tracks it, got %r" % (path, n, note))
                continue
            allow[(f, fn, member)] = note
    return allow, problems


def read_unresolved(path):
    """{(pattern, callback)} -> note, plus parse problems.

    A registered non-query callback whose definition is outside the scan set
    cannot be analysed, so it is DECLARED here against a reason that was
    checked, never assumed. Empty since round 3: libscpi's eight table
    callbacks used to live here, and now resolve inside its indexed layer.
    """
    allow, problems = {}, []
    if not os.path.exists(path):
        return allow, ["unresolved-callback list %r not found" % path]
    with open(path, encoding="utf-8") as fh:
        for n, line in enumerate(fh, 1):
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            parts = [p.strip() for p in s.split("\t") if p.strip()]
            if len(parts) != 3:
                problems.append("%s:%d: expected '<pattern>\\t<callback>\\t"
                                "#<issue>', got %r" % (path, n, s))
                continue
            pattern, cb, note = parts
            if not re.match(r"^#\d+$", note):
                problems.append("%s:%d: third field must be the issue that "
                                "tracks it, got %r" % (path, n, note))
                continue
            allow[(pattern, cb)] = note
    return allow, problems


def read_external(path):
    """{(file, line, callee)} -> note, plus parse problems.

    One call site per line, `<file>:<line>\\t<callee>\\t#<issue>`: a call
    that passes a context to a callee with NO source anywhere in the scan
    set (a toolchain function). Keyed on the line on purpose: a declaration
    covers the call it was checked against and no other.
    """
    allow, problems = {}, []
    if not os.path.exists(path):
        return allow, ["external-callee list %r not found" % path]
    with open(path, encoding="utf-8") as fh:
        for n, line in enumerate(fh, 1):
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            parts = [p.strip() for p in s.split("\t") if p.strip()]
            where = re.match(r"^(\S+):(\d+)$", parts[0]) if parts else None
            if len(parts) != 3 or not where:
                problems.append("%s:%d: expected '<file>:<line>\\t<callee>\\t"
                                "#<issue>', got %r" % (path, n, s))
                continue
            if not re.match(r"^#\d+$", parts[2]):
                problems.append("%s:%d: third field must be the issue that "
                                "tracks it, got %r" % (path, n, parts[2]))
                continue
            allow[(where.group(1), int(where.group(2)), parts[1])] = parts[2]
    return allow, problems


def evaluate(findings, refusals, stats, allow, indirect_allow,
             unresolved_allow, external_allow, paths):
    """-> [problem]: what the gate fails on. Shared by `main` and the
    self-test, so a fixture is judged exactly as the real tree is."""
    bad = list(refusals)

    # A non-query callback the gate could not analyse at all. Undeclared, this
    # used to be a silent pass -- the gate reporting clean on a command it
    # never looked at.
    seen_unresolved = set(stats.get("unresolved", []))
    for key in sorted(seen_unresolved - set(unresolved_allow)):
        bad.append("%s (%s) is registered without '?' but its callback is "
                   "defined outside the scanned sources, so this gate did NOT "
                   "analyse it. Declare it in %s against a CHECKED reason, or "
                   "bring its definition into the scan set."
                   % (key[0], key[1], paths["unresolved"]))
    for key in sorted(set(unresolved_allow) - seen_unresolved):
        bad.append("%s (%s) now resolves inside the scanned sources. Remove "
                   "the line from %s so it is analysed rather than exempted."
                   % (key[0], key[1], paths["unresolved"]))

    # An indirection inside the non-query closure is the one way a write can
    # hide from this gate, so an undeclared one FAILS rather than passing
    # quietly. This is the "follow it or refuse it" half of the design.
    seen_indirect = set(stats.get("indirect", []))
    for key in sorted(seen_indirect - set(indirect_allow)):
        bad.append("%s: %s() calls through member %r, which this checker "
                   "cannot resolve, so a response write behind it would be "
                   "MISSED. Declare it in %s with the issue that tracks it, "
                   "or make the call direct."
                   % (key[0], key[1], key[2], paths["indirect"]))
    for key in sorted(set(indirect_allow) - seen_indirect):
        bad.append("%s: %s() no longer makes the declared call %r inside the "
                   "non-query closure (or the declaration was refused). "
                   "Remove the line from %s -- a stale declaration hides the "
                   "next real one." % (key[0], key[1], key[2],
                                       paths["indirect"]))

    # A context handed to a callee with no source here: declared per call
    # site, both directions, like the others.
    seen_external = set(stats.get("external", []))
    for key in sorted(seen_external - set(external_allow)):
        bad.append("%s:%d passes the context to %s(), which has no source in "
                   "the scan set, so a response write behind it would be "
                   "MISSED. If it is a toolchain function that cannot reach "
                   "the stream, declare this call site in %s."
                   % (key[0], key[1], key[2], paths["external"]))
    for key in sorted(set(external_allow) - seen_external):
        bad.append("%s:%d: the declared call to %s() is no longer an "
                   "unresolved context-carrying call in the non-query "
                   "closure (moved, removed, or the name now RESOLVES and is "
                   "followed). Remove or correct the line in %s."
                   % (key[0], key[1], key[2], paths["external"]))

    new = [(p, c, w) for p, c, w in findings if (p, c) not in allow]
    for pattern, cb, where in new:
        bad.append("%s (%s) writes to the response stream %s, and has no "
                   "allowlist entry. A command without '?' produces no "
                   "response, so this text lands in the NEXT query's reply."
                   % (pattern, cb, where))

    # Shrink-only. An entry that no longer writes must be REMOVED, or the
    # file becomes a list of stale exemptions indistinguishable from live
    # ones -- and the next real instance could be added to it unnoticed.
    live = {(p, c) for p, c, _ in findings}
    for key in sorted(set(allow) - live):
        bad.append("%s (%s) is on the allowlist but no longer writes. Remove "
                   "the line: a stale exemption reads exactly like a live one."
                   % key)
    return bad


_EPILOG = """\
Tripwire, not a proof. It catches the direct and common forms of a non-query
command writing to the response stream. Round 8 is the FINAL round (later
findings: daqifi/daqifi-nyquist-firmware#1352). Fixed in r8: a query is
classified by the pattern's LAST character, as libscpi does. Eleven shapes
pass SILENTLY while the
command writes (see the module docstring, "Known misses"):
  1. member store with a ?: or cast right side, or a member-to-member copy
  2. local function pointer sharing a name with a file-scope function
  3. context passed through a call resolved indirectly (fp = Relay; fp(ctx))
  4. an identifier ending in _t is assumed to be a type
  5. a parenthesised context alias (void *a = (context);) read as a cast
  6. a function that returns its context argument is not an alias
  7. stores through a struct's own address (memcpy(&s, ...), a union)
  8. a call through a named, unresolved pointer that receives no context
  9. a designated initializer inside a macro (#define INIT { .run = W }):
     the member counts as resolved but its callback edge is never added
  10. an explicitly sized array (scpi_command_t t[3] = {...}) is neither
     checked nor refused by the table rule
  11. a direct wifi_tcp_server_WriteBuffer call is not treated as a sink
     (adding it moved the real tree from 15 to 16 writers; reverted)
Table rule (round 7; supersedes the round-5/round-6 fixes): every item of
every scpi_command_t <name>[] = { array (empty brackets; sized arrays are
miss 10) must be exactly one designated .pattern string + .callback
identifier, or the last-item terminator; anything else fails the gate.
Also not claimed: control flow (over-approximates) and the preprocessor
(macro bodies are not read for member targets: under-approximates, miss 9).
"""


def main():
    ap = argparse.ArgumentParser(
        description=__doc__.splitlines()[0],
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=_EPILOG)
    ap.add_argument("--root", default="firmware/src",
                    help="source root to scan (default: firmware/src)")
    ap.add_argument("--scpi",
                    default="firmware/src/services/SCPI/SCPIInterface.c",
                    help="the file holding the SCPI command table")
    ap.add_argument("--allow",
                    default="tools/lint/scpi_nonquery_write-allow.txt")
    ap.add_argument("--indirect",
                    default="tools/lint/scpi_nonquery_write-indirect.txt",
                    help="declared calls the checker does not follow")
    ap.add_argument("--unresolved",
                    default="tools/lint/scpi_nonquery_write-unresolved.txt",
                    help="declared callbacks defined outside the scan set")
    ap.add_argument("--external",
                    default="tools/lint/scpi_nonquery_write-external.txt",
                    help="declared context-carrying calls to callees with no "
                         "source in the scan set")
    ap.add_argument("--list", action="store_true",
                    help="print every finding and every query that writes")
    ap.add_argument("--self-test", action="store_true",
                    help="prove the checker on synthetic sources, then exit")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    allow, allow_problems = read_allow(args.allow)
    indirect_allow, indirect_problems = read_indirect(args.indirect)
    unresolved_allow, unresolved_problems = read_unresolved(args.unresolved)
    external_allow, external_problems = read_external(args.external)
    findings, qwrites, refusals, stats = analyse(
        args.root, args.scpi, frozenset(indirect_allow))

    if stats:
        print("scanned %d file(s) + %d libscpi file(s): %d function(s), %d "
              "macro(s); %d registration(s), %d without '?'; %d write "
              "directly; examined %d in the non-query closure"
              % (stats["files"], stats["libscpi_files"], stats["functions"],
                 stats["macros"], stats["registrations"], stats["non_query"],
                 stats["writers"], stats["examined"]))

    if args.list:
        for pattern, cb, where in findings:
            mark = "allowed" if (pattern, cb) in allow else "NEW"
            print("  [%-7s] %-42s %-28s %s" % (mark, pattern, cb, where))
        if qwrites:
            print("  -- queries that write (expected, context only) --")
            for pattern, cb, where in qwrites[:5]:
                print("  [query  ] %-42s %-28s %s" % (pattern, cb, where))
            print("  ... %d total" % len(qwrites))

    bad = allow_problems + indirect_problems + unresolved_problems \
        + external_problems
    if stats and not stats["libscpi_files"]:
        bad.append("no libscpi sources under %r/%s: libscpi's table callbacks "
                   "and every helper they call would be unresolved. The "
                   "library moved -- update _LIBSCPI_DIRS."
                   % (args.root, _LIBSCPI_DIRS[0]))
    bad += evaluate(findings, refusals, stats, allow, indirect_allow,
                    unresolved_allow, external_allow,
                    {"indirect": args.indirect, "unresolved": args.unresolved,
                     "external": args.external})

    if bad:
        print("")
        for msg in bad:
            print("  - %s" % msg)
        print("")
        print("FAIL: %d problem(s)" % len(bad))
        return 1
    print("OK: %d non-query command(s) write, all %d allowlisted under #1274"
          % (len(findings), len(allow)))
    return 0


# ---------------------------------------------------------------------------
# Self-test. Each synthetic case covers ONE syntactic route to a write, plus
# the vacuity cases that must FAIL -- a checker that examines nothing reports
# a pass, so "it passed" is only meaningful if these refuse.
# ---------------------------------------------------------------------------
_TABLE = '''
const scpi_command_t scpi_commands[] = {
%s
    {.pattern = NULL, .callback = NULL,},
};
'''


def _case(entries, code):
    return (_TABLE % entries) + code


_SELFTEST = [
    ("a direct write in a non-query callback is REFUSED",
     _case('    {.pattern = "SYST:THING", .callback = CbDirect,},',
           '''
static scpi_result_t CbDirect(scpi_t * context) {
    context->interface->write(context, "done\\n", 5);
    return SCPI_RES_OK;
}
'''), ["SYST:THING"]),

    # r7 (audit r6 finding 2): UsbCdc_WriteToBuffer is the USB response
    # stream's own sink -- the SCPI USB interface's write ends there -- so a
    # non-query callback calling it directly is a response write. A quiet
    # non-query row sits beside it as the control.
    ("a direct UsbCdc_WriteToBuffer call in a non-query callback is REFUSED",
     _case('    {.pattern = "SYST:USBW", .callback = CbUsbW,},\n'
           '    {.pattern = "SYST:QUIET", .callback = CbQuiet,},',
           '''
static scpi_result_t CbUsbW(scpi_t * context) {
    UsbCdc_WriteToBuffer(NULL, "done\\n", 5);
    return SCPI_RES_OK;
}
static scpi_result_t CbQuiet(scpi_t * context) {
    return SCPI_RES_OK;
}
'''), ["SYST:USBW"]),

    ("a write through a HELPER is REFUSED",
     _case('    {.pattern = "SYST:VIA", .callback = CbVia,},',
           '''
static void HelperWrite(scpi_t * context) {
    scpi_printf("hello\\n");
}
static scpi_result_t CbVia(scpi_t * context) {
    HelperWrite(context);
    return SCPI_RES_OK;
}
'''), ["SYST:VIA"]),

    # The hole that makes a miss a FALSE NEGATIVE. The writer is never
    # called by name at the pass site.
    ("a write through a FUNCTION-POINTER ARGUMENT is REFUSED",
     _case('    {.pattern = "SYST:PTR", .callback = CbPtr,},',
           '''
static void Writer(scpi_t * context) {
    SCPI_ResultInt(context, 1);
}
static void Runner(scpi_t * context, void (*fn)(scpi_t *)) {
    fn(context);
}
static scpi_result_t CbPtr(scpi_t * context) {
    Runner(context, Writer);
    return SCPI_RES_OK;
}
'''), ["SYST:PTR"]),

    ("a write on an ERROR branch only is REFUSED",
     _case('    {.pattern = "SYST:ELSE", .callback = CbElse,},',
           '''
static scpi_result_t CbElse(scpi_t * context) {
    if (Ready()) {
        return SCPI_RES_OK;
    } else {
        context->interface->write(context, "nope\\n", 5);
        return SCPI_RES_ERR;
    }
}
'''), ["SYST:ELSE"]),

    ("a '?' command that writes PASSES",
     _case('    {.pattern = "SYST:THING?", .callback = CbQuery,},',
           '''
static scpi_result_t CbQuery(scpi_t * context) {
    SCPI_ResultInt(context, 7);
    return SCPI_RES_OK;
}
'''), []),

    # r8 (audit r7 finding 2): libscpi (utils.c:522) treats a pattern as a
    # query only when its LAST character is '?', so an optional `[?]` suffix
    # is a NON-query. The plain `SYST:X?` writer beside it is the control.
    ("a writer on a pattern with an optional [?] suffix is REFUSED",
     _case('    {.pattern = "SYST:OPTIONAL[?]", .callback = CbOpt,},\n'
           '    {.pattern = "SYST:X?", .callback = CbXq,},',
           '''
static scpi_result_t CbOpt(scpi_t * context) {
    SCPI_ResultInt(context, 7);
    return SCPI_RES_OK;
}
static scpi_result_t CbXq(scpi_t * context) {
    SCPI_ResultInt(context, 8);
    return SCPI_RES_OK;
}
'''), ["SYST:OPTIONAL[?]"]),

    ("a non-query callback that writes NOTHING passes",
     _case('    {.pattern = "SYST:QUIET", .callback = CbQuiet,},',
           '''
static scpi_result_t CbQuiet(scpi_t * context) {
    DoWork();
    return SCPI_RES_OK;
}
'''), []),

    # A write in a char literal or a comment must not count: cdef's mask
    # blanks both, and the '"' char literal is the case that swallowed code
    # in an earlier hand-rolled scanner.
    ("a sink named only in a comment or a char literal passes",
     _case('    {.pattern = "SYST:TEXT", .callback = CbText,},',
           '''
static scpi_result_t CbText(scpi_t * context) {
    char q = '"';
    /* does not scpi_printf( anything */
    return SCPI_RES_OK;
}
'''), []),

    # Audit r1, finding 1/5: a write reached through a HEADER-defined helper.
    # With a `.c`-only scan set this was a silent leaf, and live non-query
    # callbacks already reach `SCPIInterface.h` helpers today. The helper is
    # written into the fixture's header by `_case_header` below.
    ("a write through a HEADER-defined helper is REFUSED",
     _case('    {.pattern = "SYST:HDR", .callback = CbHdr,},',
           '''
static scpi_result_t CbHdr(scpi_t * context) {
    HeaderWrite(context);
    return SCPI_RES_OK;
}
'''), ["SYST:HDR"]),
]

# Fixture header for the case above: the writer lives in a `.h`, which is the
# whole point of the case.
_CASE_HEADER = '''
static inline void HeaderWrite(scpi_t * context) {
    scpi_printf(context, "from a header\\n");
}
'''

# ---- round 3 (the r2 audit's misses) -------------------------------------
# Each row: id, why, the callback's code, extra files {relpath: text}, the
# declared lists, the findings it must report, and a substring that must
# appear among the gate's problems (None: the gate must PASS outright).
# `R2` says what the round-2 checker did with the same input, measured by
# running these rows against `git show fc700fda:tools/lint/...`.

# A minimal libscpi layer: one result function that writes through a
# prefix-free internal helper (so only STRUCTURAL following catches it) and
# an identity query built on it. Shape of the real ieee488.c/parser.c.
_FAKE_LIBSCPI = {
    "libraries/scpi/libscpi/src/parser.c": '''
static size_t writeData(scpi_t * context, const char * data, size_t len) {
    return context->interface->write(context, data, len);
}
size_t SCPI_ResultCharacters(scpi_t * context, const char * data, size_t len) {
    return writeData(context, data, len);
}
scpi_bool_t SCPI_ParamInt32(scpi_t * context, int32_t * value, scpi_bool_t mandatory) {
    *value = 0;
    return TRUE;
}
''',
    "libraries/scpi/libscpi/src/ieee488.c": '''
scpi_result_t SCPI_CoreIdnQ(scpi_t * context) {
    writeData(context, "DAQiFi", 6);
    return SCPI_RES_OK;
}
''',
}

# libscpi's error emission and parser entry, and the code of ours that they
# meet: the `**ERROR` writer installed as `.error`, and a console callback,
# registered from a power-up path, that feeds the parser.
_FAKE_LIBSCPI_ERR = {
    "libraries/scpi/libscpi/src/error.c": '''
static void SCPI_ErrorEmit(scpi_t * context, int16_t err) {
    if (context->interface && context->interface->error) {
        context->interface->error(context, err);
    }
}
void SCPI_ErrorPush(scpi_t * context, int16_t err) {
    SCPI_ErrorEmit(context, err);
}
''',
    "libraries/scpi/libscpi/src/parser.c": '''
static size_t writeData(scpi_t * context, const char * data, size_t len) {
    return context->interface->write(context, data, len);
}
scpi_bool_t SCPI_Input(scpi_t * context, const char * data, int len) {
    writeData(context, ";", 1);
    return TRUE;
}
''',
}
_IFACE_STRUCT = '''
struct _scpi_interface_t {
    size_t (*error)(scpi_t * context, int16_t err);
};
'''
_CUT_OURS = _IFACE_STRUCT + '''
static size_t ErrWriter(scpi_t * context, int16_t err) {
    scpi_printf(context, "**ERROR\\n");
    return 0;
}
static scpi_interface_t iface = { .error = ErrWriter, };
static int CommandComplete(int argc, const char * const * argv) {
    return SCPI_Input(&gClient.scpiContext, argv[0], argc);
}
static scpi_result_t CbSet(scpi_t * context) {
    SCPI_ErrorPush(context, -222);
    return SCPI_RES_ERR;
}
static scpi_result_t CbPow(scpi_t * context) {
    console_set_callback(&gConsole, CommandComplete);
    return SCPI_RES_OK;
}
'''

_HELPER_BODY = '''{
    scpi_printf(context, "x\\n");
}
static scpi_result_t CbH(scpi_t * context) {
    H(context);
    return SCPI_RES_OK;
}
'''
_REG_H = '    {.pattern = "SYST:ATTR", .callback = CbH,},'


def _r3(rid, why, entries, code, files=None, expect=(), problem=None,
        external=None, indirect=None):
    return {"id": rid, "why": why, "source": _case(entries, code),
            "files": files or {}, "expect": list(expect),
            "problem": problem, "external": external or {},
            "indirect": indirect or {}}


_SELFTEST_R3 = [
    _r3("libscpi-callee",
        "a libscpi callee that writes (SCPI_CoreIdnQ) is FOLLOWED into the "
        "libscpi layer and reported. R2: libscpi was excluded, the call was "
        "a silent leaf, the gate PASSED",
        '    {.pattern = "SYST:IDN", .callback = CbIdn,},',
        '''
static scpi_result_t CbIdn(scpi_t * context) {
    SCPI_CoreIdnQ(context);
    return SCPI_RES_OK;
}
''', files=_FAKE_LIBSCPI, expect=["SYST:IDN"]),

    _r3("libscpi-absent",
        "the same call with NO libscpi source to follow is REFUSED as a "
        "context-carrying call to an unnamed target. R2: silent leaf, PASS",
        '    {.pattern = "SYST:IDN", .callback = CbIdn,},',
        '''
static scpi_result_t CbIdn(scpi_t * context) {
    SCPI_CoreIdnQ(context);
    return SCPI_RES_OK;
}
''', problem="passes the context to SCPI_CoreIdnQ()"),

    _r3("libscpi-reader",
        "a libscpi callee that only READS (SCPI_ParamInt32) is followed and "
        "does NOT make its caller a writer -- the control for the row above",
        '    {.pattern = "SYST:SET", .callback = CbSet,},',
        '''
static scpi_result_t CbSet(scpi_t * context) {
    int32_t v;
    SCPI_ParamInt32(context, &v, TRUE);
    return SCPI_RES_OK;
}
''', files=_FAKE_LIBSCPI),

    _r3("local-pointer",
        "a call through a LOCAL function pointer is resolved through its "
        "assignment and reported. R2: `fp` was a silent leaf, PASS",
        '    {.pattern = "SYST:LOCAL", .callback = CbLocal,},',
        '''
static void Writer(scpi_t * context) {
    scpi_printf(context, "x\\n");
}
static scpi_result_t CbLocal(scpi_t * context) {
    void (*fp)(scpi_t *) = Writer;
    fp(context);
    return SCPI_RES_OK;
}
''', expect=["SYST:LOCAL"]),

    _r3("local-pointer-sink",
        "a local function pointer holding the SINK itself is reported. R2: "
        "`SCPI_ResultInt32;` has no `(`, so no sink matched, PASS",
        '    {.pattern = "SYST:LSINK", .callback = CbLSink,},',
        '''
static scpi_result_t CbLSink(scpi_t * context) {
    size_t (*fp)(scpi_t *, int32_t) = SCPI_ResultInt32;
    fp(context, 7);
    return SCPI_RES_OK;
}
''', expect=["SYST:LSINK"]),

    _r3("local-pointer-unnamed",
        "a local pointer whose value cannot be named is REFUSED, not "
        "assumed harmless. R2: silent leaf, PASS",
        '    {.pattern = "SYST:LOOK", .callback = CbLook,},',
        '''
static scpi_result_t CbLook(scpi_t * context) {
    void (*fp)(scpi_t *) = gHooks[context->idx];
    fp(context);
    return SCPI_RES_OK;
}
''', problem="calls through 'fp' with the context"),

    _r3("paren-sink",
        "a PARENTHESISED callee `(SCPI_ResultInt32)(context, 7)` is "
        "reported. R2: the sink regex needs `(` right after the name, PASS",
        '    {.pattern = "SYST:PAREN", .callback = CbParen,},',
        '''
static scpi_result_t CbParen(scpi_t * context) {
    (SCPI_ResultInt32)(context, 7);
    return SCPI_RES_OK;
}
''', expect=["SYST:PAREN"]),

    _r3("paren-helper",
        "`(Writer)(context)` and `(*Writer)(context)` reach our own writer. "
        "R2: no `Writer(` in the text, so no edge, PASS",
        '    {.pattern = "SYST:PH", .callback = CbPH,},\n'
        '    {.pattern = "SYST:PS", .callback = CbPS,},',
        '''
static void Writer(scpi_t * context) {
    scpi_printf(context, "x\\n");
}
static scpi_result_t CbPH(scpi_t * context) {
    (Writer)(context);
    return SCPI_RES_OK;
}
static scpi_result_t CbPS(scpi_t * context) {
    ((*Writer))(context);
    return SCPI_RES_OK;
}
''', expect=["SYST:PH", "SYST:PS"]),

    _r3("param-pointer-unnamed",
        "a function-pointer PARAMETER whose caller passes something this "
        "graph cannot name is REFUSED. R2: `fn(context)` a leaf, PASS",
        '    {.pattern = "SYST:FWD", .callback = CbFwd,},',
        '''
static void Run(scpi_t * context, void (*fn)(scpi_t *)) {
    fn(context);
}
static scpi_result_t CbFwd(scpi_t * context) {
    Run(context, gHooks[0]);
    return SCPI_RES_OK;
}
''', problem="calls through parameter 'fn'"),

    _r3("macro-sink",
        "a MACRO wrapping the sink, handed the context, is reported. R2: "
        "directives are blanked, so `REPLY(` was a silent leaf, PASS",
        '    {.pattern = "SYST:MAC", .callback = CbMac,},',
        '''
#define REPLY(c, s) SCPI_ResultText((c), (s))
static scpi_result_t CbMac(scpi_t * context) {
    REPLY(context, "ok");
    return SCPI_RES_OK;
}
''', expect=["SYST:MAC"]),

    # Attribute placements on the WRITER's definition. Leading, stacked and
    # inside-the-declarator are valid GCC (host gcc 13.3 and xc32-gcc v4.60,
    # -fsyntax-only, 2026-11-21); between-name-and-params and after-params
    # are rejected by both, and still must not be lost silently.
    _r3("attr-leading",
        "a LEADING attribute on a writer's definition is REFUSED by "
        "compiler_view. R2: the writer vanished from the graph, PASS",
        _REG_H, "__attribute__((noinline)) static void H(scpi_t * context)\n"
        + _HELPER_BODY, problem="grammar does not read"),
    _r3("attr-stacked",
        "two STACKED attributes on a writer's definition are REFUSED. R2: "
        "read as a function named `__attribute__`, PASS",
        _REG_H, "static void __attribute__((noinline)) __attribute__((unused))"
        " H(scpi_t * context)\n" + _HELPER_BODY,
        problem="grammar does not read"),
    _r3("attr-declarator",
        "an attribute INSIDE the declarator's parentheses is REFUSED. R2: "
        "the writer vanished, PASS",
        _REG_H, "static void (__attribute__((noinline)) H)(scpi_t * context)\n"
        + _HELPER_BODY, problem="grammar does not read"),
    _r3("attr-between",
        "an attribute between the name and the parameter list (GCC rejects "
        "it) is REFUSED. R2: read as `__attribute__`, PASS",
        _REG_H, "static void H __attribute__((noinline)) (scpi_t * context)\n"
        + _HELPER_BODY, problem="grammar does not read"),
    _r3("attr-trailing",
        "an attribute AFTER the parameter list (GCC rejects it) is read as "
        "H, and the write reported. R2: the same -- a regression pin",
        _REG_H, "static void H(scpi_t * context) __attribute__((noinline))\n"
        + _HELPER_BODY, expect=["SYST:ATTR"]),
    _r3("attr-own-line",
        "an attribute on its OWN line above the definition is read, and the "
        "write reported. R2: the same -- the control for the refusals",
        _REG_H, "__attribute__((noinline))\nstatic void H(scpi_t * context)\n"
        + _HELPER_BODY, expect=["SYST:ATTR"]),

    # ---- the declarations cannot mask a write ----
    _r3("external-masks-nothing",
        "a call site declared EXTERNAL whose callee DOES have a writing "
        "definition is still REPORTED, and the declaration flagged stale",
        '    {.pattern = "SYST:EXT", .callback = CbExt,},',
        '''
static void memset_like(scpi_t * context) {
    scpi_printf(context, "x\\n");
}
static scpi_result_t CbExt(scpi_t * context) {
    memset_like(context);
    return SCPI_RES_OK;
}
''', expect=["SYST:EXT"], problem="is no longer an unresolved",
        external={("services/SCPI/SCPIInterface.c", 11, "memset_like"):
                  "#1274"}),
    _r3("external-declared",
        "a context handed to a callee with NO source passes once its call "
        "site is declared (the toolchain-`memset` case)",
        '    {.pattern = "SYST:MS", .callback = CbMs,},',
        '''
static scpi_result_t CbMs(scpi_t * context) {
    memset(context, 0, 4);
    return SCPI_RES_OK;
}
''', external={("services/SCPI/SCPIInterface.c", 8, "memset"): "#1274"}),
    _r3("external-wrong-line",
        "...and a declaration for a DIFFERENT line covers nothing",
        '    {.pattern = "SYST:MS", .callback = CbMs,},',
        '''
static scpi_result_t CbMs(scpi_t * context) {
    memset(context, 0, 4);
    return SCPI_RES_OK;
}
''', problem="passes the context to memset()",
        external={("services/SCPI/SCPIInterface.c", 9, "memset"): "#1274"}),
    _r3("cut-masks-nothing",
        "declaring OUR OWN resolvable `->error(` member does not cut it: the "
        "write is still reported and the declaration refused",
        '    {.pattern = "SYST:ERR", .callback = CbErr,},',
        _IFACE_STRUCT + '''
static size_t ErrWriter(scpi_t * context, int16_t err) {
    scpi_printf(context, "**ERROR\\n");
    return 0;
}
static scpi_interface_t iface = { .error = ErrWriter, };
static scpi_result_t CbErr(scpi_t * context) {
    context->interface->error(context, 1);
    return SCPI_RES_OK;
}
''', expect=["SYST:ERR"], problem="IS resolvable",
        indirect={("services/SCPI/SCPIInterface.c", "CbErr", "error"):
                  "#1274"}),
    _r3("cut-not-a-dispatcher",
        "declaring a direct call to an ordinary libscpi WRITER does not cut "
        "it: only the parser entry points may be declared",
        '    {.pattern = "SYST:IDN", .callback = CbIdn,},',
        '''
static scpi_result_t CbIdn(scpi_t * context) {
    SCPI_CoreIdnQ(context);
    return SCPI_RES_OK;
}
''', files=_FAKE_LIBSCPI, expect=["SYST:IDN"],
        problem="may not be declared",
        indirect={("services/SCPI/SCPIInterface.c", "CbIdn",
                   "SCPI_CoreIdnQ"): "#1274"}),

    # ---- the two declared cuts the real tree needs, each with its control --
    _r3("cut-error-undeclared",
        "libscpi's `->error` route to our `**ERROR` writer is FOLLOWED when "
        "not declared -- the control for the row below",
        '    {.pattern = "SYST:SET", .callback = CbSet,},',
        _CUT_OURS, files=_FAKE_LIBSCPI_ERR, expect=["SYST:SET"]),
    _r3("cut-error-declared",
        "...and declared at the LIBSCPI call site, it is cut: the gate passes",
        '    {.pattern = "SYST:SET", .callback = CbSet,},',
        _CUT_OURS, files=_FAKE_LIBSCPI_ERR,
        indirect={("libraries/scpi/libscpi/src/error.c", "SCPI_ErrorEmit",
                   "error"): "#1274"}),
    _r3("cut-dispatcher-undeclared",
        "a transport's call into libscpi's parser, reached through a console "
        "registration, is FOLLOWED when not declared -- the control",
        '    {.pattern = "SYST:POW", .callback = CbPow,},',
        _CUT_OURS, files=_FAKE_LIBSCPI_ERR, expect=["SYST:POW"]),
    _r3("cut-dispatcher-declared",
        "...and declared, it is cut: the gate passes",
        '    {.pattern = "SYST:POW", .callback = CbPow,},',
        _CUT_OURS, files=_FAKE_LIBSCPI_ERR,
        indirect={("services/SCPI/SCPIInterface.c", "CommandComplete",
                   "SCPI_Input"): "#1274"}),
]


# ---- round 4 (the r3 audit's misses, and the INVERSION's generalisation) --
# Every row is red on 74131e64 (the r3 head) unless its `why` says CONTROL;
# a control must PASS on both. The audit's exact constructs come first, then
# one construct per class that the audit did NOT report -- the proof that
# the rule refuses a class, not a list.
_AUDIT_REG = '    {.pattern = "SYST:AUDIT", .callback = CbAudit,},'
_WRITER = '''
static void Writer(scpi_t * context) {
    scpi_printf(context, "ack\\n");
}
static void Quiet(scpi_t * context) {
    (void)context;
}
'''
_HOOKS = _WRITER + '''
static void (*hooks[])(scpi_t *) = { Writer };
'''
_HOOK = _WRITER + '''
static void (*hook)(scpi_t *) = Writer;
'''


def _cb(body):
    return ('static scpi_result_t CbAudit(scpi_t * context) {\n%s\n'
            '    return SCPI_RES_OK;\n}\n' % body)


def _hook_struct(member, decls):
    return ("struct Hook { void (*%s)(scpi_t *); };\n" % member) + _WRITER \
        + decls


_SELFTEST_R4 = [
    # A: object-like macros, followed from a function body.
    _r3("r4-f0-macro-expr",
        "audit r3 finding 0: `AUDIT_ACK;` where the macro is an expression "
        "that writes. R3: bare macro names were followed only inside macros",
        _AUDIT_REG, '#define AUDIT_ACK scpi_printf(context, "ack\\n")\n'
        + _cb("    AUDIT_ACK;"), expect=["SYST:AUDIT"]),
    _r3("r4-f5-macro-stmt",
        "audit r3 finding 5: a `do { } while (0)` statement macro that writes",
        _AUDIT_REG, '#define REPLY do { scpi_printf(context, "unexpected\\n");'
        ' } while (0)\n' + _cb("    REPLY;"), expect=["SYST:AUDIT"]),
    _r3("r4-macro-of-macro",
        "NEW: a bare macro wrapping a bare macro that writes, followed "
        "transitively",
        _AUDIT_REG, '#define INNER scpi_printf(context, "x\\n")\n'
        '#define OUTER INNER\n' + _cb("    OUTER;"), expect=["SYST:AUDIT"]),
    _r3("r4-macro-of-macro-ctx",
        "NEW: a macro wrapping a macro that IS the context, handed to an "
        "unnamed pointer -- the context is followed through both expansions",
        _AUDIT_REG, _HOOK + '#define CTX context\n#define FIRE hook(CTX)\n'
        + _cb("    FIRE;"), problem="calls through 'hook' with the context"),
    _r3("r4-macro-control",
        "CONTROL: bare macros that are constants or flow (`LIMIT`, `DONE`) "
        "are followed and the gate still passes",
        _AUDIT_REG, '#define LIMIT 5\n#define DONE return SCPI_RES_OK\n'
        'static scpi_result_t CbAudit(scpi_t * context) {\n'
        '    int n = LIMIT;\n    (void)n;\n    DONE;\n}\n'),

    # B: computed callees.
    _r3("r4-f1-hooks0",
        "audit r3 finding 1: `hooks[0](context)` through an initialised "
        "array. R3: invisible to `_calls` and to the refusal",
        _AUDIT_REG, _HOOKS + _cb("    hooks[0](context);"),
        problem="computed callee 'hooks[0]'"),
    _r3("r4-f6-hooks0",
        "audit r3 finding 6 (blind duplicate of 1), its own text",
        _AUDIT_REG, _HOOKS.replace('"ack', '"unexpected')
        + _cb("    hooks[0](context);"), problem="computed callee 'hooks[0]'"),
    _r3("r4-hooks-i",
        "NEW: `hooks[i](context)` with `i` a variable",
        _AUDIT_REG, _HOOKS + _cb("    int i = 0;\n    hooks[i](context);"),
        problem="computed callee 'hooks[i]'"),
    _r3("r4-call-result",
        "NEW: `get()(context)` -- a callee that is a call's result",
        _AUDIT_REG, _WRITER + 'typedef void (*hook_fn)(scpi_t *);\n'
        'static hook_fn get(void) {\n    return Writer;\n}\n'
        + _cb("    get()(context);"), problem="computed callee 'get()'"),
    _r3("r4-computed-noarg",
        "NEW: `hooks[0]()` with NO argument, whose target writes through "
        "the GLOBAL context",
        _AUDIT_REG, 'static void GWriter(void) {\n'
        '    scpi_printf(&gClient.scpiContext, "ack\\n");\n}\n'
        'static void (*hooks[])(void) = { GWriter };\n'
        + _cb("    hooks[0]();"), problem="computed callee 'hooks[0]'"),
    _r3("r4-computed-control",
        "CONTROL: `(void)(context)`, `(void)(USB_EVT *)(context)` (a type "
        "this graph does not index) and `if (context) (void)Quiet(context)` "
        "are casts and a statement, not computed calls -- the gate passes",
        _AUDIT_REG, _WRITER + _cb("    (void)(context);\n"
                                  "    (void)(USB_EVT *)(context);\n"
                                  "    if (context) (void)Quiet(context);")),

    # C: a member is resolved only when EVERY value it can hold is named.
    _r3("r4-f2-run",
        "audit r3 finding 2: `{ .run = Quiet }` elsewhere certified "
        "`loud.run`, where `loud = { Writer }` positionally",
        _AUDIT_REG, _hook_struct("run", "static struct Hook quiet = "
                                 "{ .run = Quiet };\nstatic struct Hook loud ="
                                 " { Writer };\n")
        + _cb("    loud.run(context);"), problem="calls through member 'run'"),
    _r3("r4-f7-cb",
        "audit r3 finding 7: the `.cb` variant (`safe`/`active`)",
        _AUDIT_REG, _hook_struct("cb", "static struct Hook safe = "
                                 "{ .cb = Quiet };\nstatic struct Hook active ="
                                 " { Writer };\n")
        + _cb("    active.cb(context);"), problem="calls through member 'cb'"),
    _r3("r4-member-nested",
        "NEW: the positional value hidden one level down, in an EMBEDDING "
        "struct's designated initialiser: `.h = { Writer }`",
        _AUDIT_REG, _hook_struct("cb", "static struct Hook safe = "
                                 "{ .cb = Quiet };\nstruct Outer { struct Hook "
                                 "h; };\nstatic struct Outer o = { .h = "
                                 "{ Writer } };\n")
        + _cb("    o.h.cb(context);"), problem="calls through member 'cb'"),
    _r3("r4-member-store",
        "NEW: a runtime store of an unnamed value, `safe.cb = hooks[0]`",
        _AUDIT_REG, _hook_struct("cb", "static void (*hooks[])(scpi_t *) = "
                                 "{ Writer };\nstatic struct Hook safe = "
                                 "{ .cb = Quiet };\n")
        + _cb("    safe.cb = hooks[0];\n    safe.cb(context);"),
        problem="calls through member 'cb'"),
    _r3("r4-member-addr",
        "NEW: the member's ADDRESS taken, then stored through: `pp = "
        "&safe.cb; *pp = hooks[0];`",
        _AUDIT_REG, _hook_struct("cb", "static void (*hooks[])(scpi_t *) = "
                                 "{ Writer };\nstatic struct Hook safe = "
                                 "{ .cb = Quiet };\n")
        + _cb("    void (**pp)(scpi_t *) = &safe.cb;\n    *pp = hooks[0];\n"
              "    safe.cb(context);"),
        problem="calls through member 'cb'"),
    _r3("r4-member-control",
        "CONTROL: every initialiser designated and naming a silent "
        "function -- the member is complete, followed, and the gate passes",
        _AUDIT_REG, _hook_struct("cb", "static struct Hook safe = "
                                 "{ .cb = Quiet };\nstatic struct Hook active ="
                                 " { .cb = Quiet };\n")
        + _cb("    active.cb(context);")),

    # D: aliases of the context.
    _r3("r4-f3-alias",
        "audit r3 finding 3: `void *alias = context; hook(alias);` with a "
        "file-scope `hook = Writer`",
        _AUDIT_REG, _HOOK + _cb("    void *alias = context;\n"
                                "    hook(alias);"),
        problem="calls through 'hook' with the context"),
    _r3("r4-f8-alias-array",
        "audit r3 finding 8: `void *alias = context; void (*fp)(scpi_t *) = "
        "hooks[0]; fp(alias);`",
        _AUDIT_REG, _HOOKS + _cb("    void *alias = context;\n"
                                 "    void (*fp)(scpi_t *) = hooks[0];\n"
                                 "    fp(alias);"),
        problem="calls through 'fp' with the context"),
    _r3("r4-alias-of-alias",
        "NEW: an aliased alias, assigned in the 'wrong' order -- `c2 = c1; "
        "c1 = context; hook(c2);`",
        _AUDIT_REG, _HOOK + _cb("    void *c1 = 0;\n    void *c2;\n"
                                "    c2 = c1;\n    c1 = context;\n"
                                "    hook(c2);"),
        problem="calls through 'hook' with the context"),
    _r3("r4-alias-control",
        "CONTROL: an alias handed to a NAMED silent function, and data read "
        "through the context handed to a sourceless one, both pass",
        _AUDIT_REG, _WRITER + _cb("    void *alias = context;\n"
                                  "    int n = context->idx;\n"
                                  "    Quiet(alias);\n    memset(&n, 0, 4);")),
]


# #1352's four leftovers from #1277, each silent (no finding, no problem) on
# main b459f12c, and the siblings a census of each class found silent too.
def _ctx_cb(decl):
    return (_HOOK + "static scpi_result_t CbAudit(%s) {\n    hook(context);\n"
            "    return SCPI_RES_OK;\n}\n" % decl)


def _vla_cb(bound):
    return ("static void Helper(scpi_t * context, %s) { (void)a; }\n" % bound
            + _cb("    char b[8];\n    Helper(context, b);"))


_HOOK_TO = "calls through 'hook' with the context"
_SLOT = ("typedef void (*Handler)(scpi_t *);\n" + _WRITER
         + "static Handler other;\nstatic Handler *Slot(Handler ignored) "
         "{ (void)ignored; return &other; }\n")
_SELFTEST_1352 = [
    _r3("1352-member-if", "a member store inside `if ((h.run = Writer))`",
        _AUDIT_REG, _hook_struct("run", _cb(
            "    struct Hook h;\n    if ((h.run = Writer)) h.run(context);")),
        expect=["SYST:AUDIT"]),
    _r3("1352-member-paren-lvalue", "a member store `(h.run) = Writer;`",
        _AUDIT_REG, _hook_struct("run", _cb(
            "    struct Hook h;\n    (h.run) = Writer;\n    h.run(context);")),
        expect=["SYST:AUDIT"]),
    _r3("1352-member-arrow-if", "the same through `->`: `if ((p->run = W))`",
        _AUDIT_REG, "struct Hook { void (*run)(scpi_t *); };\n" + _WRITER
        + _cb("    struct Hook s, *p = &s;\n"
              "    if ((p->run = Writer)) p->run(context);"),
        expect=["SYST:AUDIT"]),
    _r3("1352-member-call-arg", "a member store as a call argument",
        _AUDIT_REG, _hook_struct("run", "static void Take(void (*f)(scpi_t *))"
                                 " { (void)f; }\n" + _cb(
            "    struct Hook h;\n    Take(h.run = Writer);\n"
            "    h.run(context);")),
        expect=["SYST:AUDIT"]),
    _r3("1352-member-addr-paren", "a member store `h.run = &(Writer);`",
        _AUDIT_REG, _hook_struct("run", _cb(
            "    struct Hook h;\n    h.run = &(Writer);\n    h.run(context);")),
        expect=["SYST:AUDIT"]),
    _r3("1352-local-paren-lvalue", "a local pointer store `(fp) = Writer;` "
        "is seen and REFUSED (main was silent); it is never resolved",
        _AUDIT_REG, _WRITER + _cb("    void (*fp)(scpi_t *) = Quiet;\n"
                                  "    (fp) = Writer;\n    fp(context);"),
        problem="calls through 'fp' with the context"),
    _r3("1352-local-double-paren", "a local pointer store `((fp)) = Writer;`",
        _AUDIT_REG, _WRITER + _cb("    void (*fp)(scpi_t *) = Quiet;\n"
                                  "    ((fp)) = Writer;\n    fp(context);"),
        problem="calls through 'fp' with the context"),
    _r3("1352-vla-bound", "a sink call in a parameter's array bound",
        _AUDIT_REG, _vla_cb('char a[scpi_printf(context, "x\\n")]'),
        expect=["SYST:AUDIT"]),
    _r3("1352-vla-bound-2d", "...in the second bound of a 2-D parameter",
        _AUDIT_REG, _vla_cb('char a[2][scpi_printf(context, "x\\n")]'),
        expect=["SYST:AUDIT"]),
    _r3("1352-vla-bound-static", "...after `static` in the bound",
        _AUDIT_REG, _vla_cb('char a[static scpi_printf(context, "x\\n")]'),
        expect=["SYST:AUDIT"]),
    _r3("1352-ctx-restrict", "a context declared `scpi_t * restrict context`",
        _AUDIT_REG, _ctx_cb("scpi_t * restrict context"), problem=_HOOK_TO),
    _r3("1352-ctx-gnu-restrict", "...`__restrict__`",
        _AUDIT_REG, _ctx_cb("scpi_t * __restrict__ context"), problem=_HOOK_TO),
    _r3("1352-ctx-atomic", "...`_Atomic`",
        _AUDIT_REG, _ctx_cb("scpi_t * _Atomic context"), problem=_HOOK_TO),
    _r3("1352-ctx-attribute", "...`__attribute__((aligned(4)))`",
        _AUDIT_REG, _ctx_cb("scpi_t * __attribute__((aligned(4))) context"),
        problem=_HOOK_TO),
    _r3("1352-control-compare",
        "CONTROL: comparisons `(h.run) == Writer` and `(fp) == Writer` are "
        "not stores, and the gate passes",
        _AUDIT_REG, _hook_struct("run", _cb(
            "    struct Hook h = { .run = Quiet };\n"
            "    void (*fp)(scpi_t *) = Quiet;\n"
            "    if ((h.run) == Writer) h.run(context);\n"
            "    if ((fp) == Writer) fp(context);"))),
    # #1462 r1: `)` before `=` that closes a CALL is no store to the name
    # inside it. `*Slot(fp) = Quiet;` stores to what Slot returns.
    _r3("1352-slot-global", "`*Slot(hook) = Quiet;` does not make the "
        "file-scope `hook` resolve to Quiet: still refused, as on main",
        _AUDIT_REG, _SLOT + "static Handler hook = Writer;\n"
        + _cb("    *Slot(hook) = Quiet;\n    hook(context);"),
        problem=_HOOK_TO),
    _r3("1352-slot-local", "`*Slot(fp) = Quiet;` leaves a local `fp = "
        "Writer` calling Writer", _AUDIT_REG, _SLOT + _cb(
            "    Handler fp = Writer;\n    *Slot(fp) = Quiet;\n"
            "    fp(context);"),
        expect=["SYST:AUDIT"]),
    _r3("1352-control-slot-member",
        "CONTROL: `*Slot(h.run) = Writer;` is no store to `run`, so a "
        "`run` only ever set to Quiet passes",
        _AUDIT_REG, "struct Hook { Handler run; };\n" + _SLOT + _cb(
            "    struct Hook h;\n    h.run = Quiet;\n"
            "    *Slot(h.run) = Writer;\n    h.run(context);")),
    # #1462 r2: a bound inside a nested declarator is never evaluated, so a
    # store there must not resolve a pointer; and the `)` ending a control
    # head is a statement start, not a callee.
    _r3("1352-nested-bound-store", "a store inside a NESTED declarator's "
        "bound does not resolve `hook`: still refused, as on main",
        _AUDIT_REG, _WRITER + "static void (*hook)(scpi_t *) = Writer;\n"
        "static void Helper(scpi_t *context, void (*unused)(char a[(hook = "
        "Quiet, 1)])) { (void)unused; hook(context); }\n"
        + _cb("    Helper(context, 0);"),
        problem="calls through 'hook'"),
    _r3("1352-sizeof-bound-store", "`char a[sizeof(hook = Quiet)]` never "
        "runs the store: `hook` is still refused, as on main (#1462 r3)",
        _AUDIT_REG, _WRITER + "static void (*hook)(scpi_t *) = Writer;\n"
        "static void Helper(scpi_t *context, char a[sizeof(hook = Quiet)]) "
        "{ (void)a; hook(context); }\n"
        + _cb("    char b[32];\n    Helper(context, b);"),
        problem="calls through 'hook'"),
    _r3("1352-grouped-bound", "a sink in a GROUPED array declarator's bound,"
        " `char (a[scpi_printf(...)])`, is found (#1462 r3)",
        _AUDIT_REG, _vla_cb('char (a[scpi_printf(context, "x\\n")])'),
        expect=["SYST:AUDIT"]),
    _r3("1352-dead-branch-file-scope", "`if (0) { (hook) = Quiet; }` does "
        "not certify a file-scope `hook = Writer`: refused, as on main "
        "(#1462 r2 ruling)",
        _AUDIT_REG, _WRITER + "static void (*hook)(scpi_t *) = Writer;\n"
        + _cb("    if (0) { (hook) = Quiet; }\n    hook(context);"),
        problem=_HOOK_TO),
    _r3("1352-file-scope-paren-store-red", "a parenthesised store to a "
        "FILE-SCOPE pointer is refused even when it is legitimate -- a "
        "deliberate, loud false RED (#1462 r2 ruling)",
        _AUDIT_REG, _WRITER + "static void (*hook)(scpi_t *) = Quiet;\n"
        + _cb("    (hook) = Quiet;\n    hook(context);"),
        problem=_HOOK_TO),
    _r3("1352-shadow-member", "an unrelated struct member named `hook` "
        "does not make `(hook) = Quiet;` certify the file-scope hook (r4)",
        _AUDIT_REG, _WRITER + "static void (*hook)(scpi_t *) = Writer;\n"
        + _cb("    struct { void (*hook)(scpi_t *); } unused;\n    (void)unused;"
              "\n    if (0) { (hook) = Quiet; }\n    hook(context);"),
        problem=_HOOK_TO),
    _r3("1352-shadow-inner-scope", "a `hook` declared in an inner block "
        "that has ended does not certify the file-scope hook (r4)",
        _AUDIT_REG, _WRITER + "static void (*hook)(scpi_t *) = Writer;\n"
        + _cb("    { void (*hook)(scpi_t *); (void)sizeof(hook); }\n"
              "    if (0) { (hook) = Quiet; }\n    hook(context);"),
        problem=_HOOK_TO),
    _r3("1352-file-scope-paren-beside-plain", "`hook = Quiet; (hook) = "
        "Writer;` is refused (main was silent: it saw only Quiet)",
        _AUDIT_REG, _WRITER + "static void (*hook)(scpi_t *) = Quiet;\n"
        + _cb("    hook = Quiet;\n    (hook) = Writer;\n    hook(context);"),
        problem=_HOOK_TO),
    _r3("1352-control-head-local", "`if (1) (fp) = Writer;` is a store to "
        "fp, so it is refused (the `)` of a control head is no callee)",
        _AUDIT_REG, _WRITER + _cb("    void (*fp)(scpi_t *) = Quiet;\n"
                                  "    if (1) (fp) = Writer;\n"
                                  "    fp(context);"),
        problem="calls through 'fp' with the context"),
    _r3("1352-control-head-member", "`while (n--) (h.run) = Writer;` stores "
        "to run", _AUDIT_REG, _hook_struct("run", _cb(
            "    struct Hook h = { .run = Quiet };\n    int n = 1;\n"
            "    while (n--) (h.run) = Writer;\n    h.run(context);")),
        expect=["SYST:AUDIT"]),
    _r3("1352-slot-paren-callee", "`*(Slot)(fp) = Quiet;` -- a `)` that "
        "closes a parenthesised CALLEE is no control head; fp stays Writer",
        _AUDIT_REG, _SLOT + _cb(
            "    Handler fp = Writer;\n    *(Slot)(fp) = Quiet;\n"
            "    fp(context);"),
        expect=["SYST:AUDIT"]),
    _r3("1352-slot-call-result", "`*Get()(fp) = Quiet;` -- a `)` that "
        "closes a CALL is no control head; fp stays Writer (Get() itself is "
        "refused as a computed callee)",
        _AUDIT_REG, _SLOT + "typedef Handler *(*Getter)(Handler);\n"
        "static Getter Get(void) { return Slot; }\n" + _cb(
            "    Handler fp = Writer;\n    *Get()(fp) = Quiet;\n"
            "    fp(context);"),
        expect=["SYST:AUDIT"], problem="computed callee 'Get()'"),
    _r3("1352-control-quiet-bounds",
        "CONTROL: array bounds that call nothing (`a[n]`, `a[sizeof(int)]`) "
        "pass",
        _AUDIT_REG, "static void Helper(scpi_t * context, int n, char a[n], "
        "char c[sizeof(int)]) { (void)a; (void)c; (void)context; }\n"
        + _cb("    char b[8];\n    Helper(context, 8, b, b);")),
]


def _ck(why, got, want):
    if got == want:
        return []
    return ["%s: got %r, want %r" % (why, got, want)]


def _write_tree(td, source, files=None):
    """A synthetic firmware/src: the table file, the SD stub, the header
    fixture, plus `files`. -> the table file's path."""
    d = os.path.join(td, "services", "SCPI")
    os.makedirs(d)
    scpi_c = os.path.join(d, "SCPIInterface.c")
    with open(scpi_c, "w") as fh:
        fh.write(source)
    # _require_scan_set insists on both real SCPI files; the synthetic
    # fixture supplies the second as an empty stub.
    with open(os.path.join(d, "SCPIStorageSD.c"), "w") as fh:
        fh.write("/* stub */\n")
    with open(os.path.join(d, "SCPIInterface.h"), "w") as fh:
        fh.write(_CASE_HEADER)
    for rel, text in (files or {}).items():
        p = os.path.join(td, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as fh:
            fh.write(text)
    return scpi_c


def run_r3_row(row, analyse_fn=None, evaluate_fn=None):
    """-> (finding patterns, gate problems) for one round-3 row, judged by
    the same `evaluate` the real gate uses. Exposed so a row can be run
    against another revision's `analyse` (the r2 proof)."""
    import tempfile
    analyse_fn = analyse_fn or analyse
    evaluate_fn = evaluate_fn or evaluate
    with tempfile.TemporaryDirectory() as td:
        scpi_c = _write_tree(td, row["source"], row["files"])
        findings, _, refusals, stats = analyse_fn(
            td, scpi_c, frozenset(row["indirect"]))
        problems = evaluate_fn(findings, refusals, stats, {},
                               row["indirect"], {}, row["external"],
                               {"indirect": "indirect.txt",
                                "unresolved": "unresolved.txt",
                                "external": "external.txt"})
    return sorted(p for p, _, _ in findings), problems


def check_r3_row(row, patterns, problems):
    """-> [failure] for one round-3 row's outcome."""
    bad = _ck("%s: findings" % row["id"], patterns, sorted(row["expect"]))
    expected_new = ["%s (" % p for p in row["expect"]]
    rest = [p for p in problems
            if not any(p.startswith(e) for e in expected_new)]
    if row["problem"] is None:
        if rest:
            bad.append("%s: the gate must PASS but reported %r"
                       % (row["id"], rest))
    elif not any(row["problem"] in p for p in problems):
        bad.append("%s: no problem mentions %r; got %r"
                   % (row["id"], row["problem"], problems))
    return bad


_R7_LIVE = '    {.pattern = "SYST:A", .callback = CbA,},\n'
_R7_END = '    {.pattern = NULL, .callback = SCPI_NotImplemented,},\n};\n'
_R7_OPEN = 'const scpi_command_t scpi_commands[] = {\n'

# (why, source, None for an ACCEPTED control with `want` rows, or the text the
# refusal must contain). Every row has a live designated row beside the
# subject, so the zero-rows guard cannot satisfy a refusal.
_R7_ROWS = [
    ("a directive-wrapped macro entry is REFUSED (r6 finding 0/3)",
     '#define AUDIT_ENTRY {"SYST:AUDIT", W}\n' + _R7_OPEN + _R7_LIVE
     + '#if 1\n    AUDIT_ENTRY,\n#endif\n' + _R7_END,
     "preprocessor directive", None),
    ("a decoy array ahead of the real one does not hide a positional "
     "entry (r6 finding 1)",
     'const scpi_command_t diag[] = {{.pattern = NULL, .callback = NULL}};\n'
     + _R7_OPEN + _R7_LIVE + '    {"SYST:AUDIT", W},\n' + _R7_END,
     "SYST:AUDIT", None),
    ("a repeated .callback designator is REFUSED (r6 finding 4)",
     _R7_OPEN + _R7_LIVE
     + '    {.pattern = "SYST:AUDIT", .callback = Quiet, .callback = W},\n'
     + _R7_END, ".callback = Quiet, .callback = W", None),
    ("a NULL-pattern item that is not last is REFUSED",
     _R7_OPEN + _R7_LIVE + '    {.pattern = NULL, .callback = NULL},\n'
     + '    {.pattern = "SYST:B", .callback = CbB,},\n' + _R7_END,
     "not the last", None),
    ("an extra field is REFUSED",
     _R7_OPEN + _R7_LIVE
     + '    {.pattern = "SYST:B", .callback = CbB, .tag = 1},\n' + _R7_END,
     ".tag = 1", None),
    ("a bare #if 0 / #endif pair inside the table is REFUSED",
     _R7_OPEN + _R7_LIVE + '#if 0\n#endif\n' + _R7_END,
     "preprocessor directive", None),
    ("rows behind a test-hook switch are accepted (#1486)",
     _R7_OPEN + _R7_LIVE + '#if HOOK_X()\n'
     '    {.pattern = "SYST:B", .callback = CbB,},\n#endif\n' + _R7_END,
     None, [("SYST:A", "CbA"), ("SYST:B", "CbB")]),
    ("...but not with an #else (#1486)",
     _R7_OPEN + '#if HOOK_X()\n' + _R7_LIVE + '#else\n'
     '    {.pattern = "SYST:B", .callback = CbB,},\n#endif\n' + _R7_END,
     "preprocessor directive", None),
    ("designated rows plus the real-style terminator are accepted",
     _R7_OPEN + _R7_LIVE + '    {.pattern = "SYST:B", .callback = CbB,},\n'
     + _R7_END, None, [("SYST:A", "CbA"), ("SYST:B", "CbB")]),
    ("`.callback` before `.pattern` is accepted",
     _R7_OPEN + _R7_LIVE + '    {.callback = CbB, .pattern = "SYST:B"},\n'
     + _R7_END, None, [("SYST:A", "CbA"), ("SYST:B", "CbB")]),
    ("no trailing commas anywhere is accepted",
     _R7_OPEN + '    { .pattern = "SYST:A", .callback = CbA },\n'
     '    { .pattern = "SYST:B", .callback = CbB },\n'
     '    { .pattern = NULL, .callback = NULL }\n};\n',
     None, [("SYST:A", "CbA"), ("SYST:B", "CbB")]),
    ("a `}` inside a pattern string is accepted",
     _R7_OPEN + '    {.pattern = "SYST:A}", .callback = CbA,},\n'
     '    {.pattern = "SYST:B", .callback = CbB,},\n' + _R7_END,
     None, [("SYST:A}", "CbA"), ("SYST:B", "CbB")]),
    ("a `{0}` terminator is accepted",
     _R7_OPEN + _R7_LIVE + '    {0}\n};\n', None, [("SYST:A", "CbA")]),
    # #1353: the mid-stream gate's `.tag` field.
    ("a trailing `.tag = SCPI_TAG_<NAME>` is accepted (#1353)",
     _R7_OPEN + _R7_LIVE
     + '    {.pattern = "SYST:B", .callback = CbB, .tag = SCPI_TAG_STREAM_OK,},\n'
     + _R7_END, None, [("SYST:A", "CbA"), ("SYST:B", "CbB")]),
    ("a `.tag` of two names joined by `|` is accepted (#1353)",
     _R7_OPEN + _R7_LIVE
     + '    {.callback = CbB, .pattern = "SYST:B", '
     '.tag = SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION},\n'
     + _R7_END, None, [("SYST:A", "CbA"), ("SYST:B", "CbB")]),
    ("a repeated `.tag` is REFUSED (#1353)",
     _R7_OPEN + _R7_LIVE
     + '    {.pattern = "SYST:B", .callback = CbB, .tag = SCPI_TAG_SESSION, '
     '.tag = SCPI_TAG_STREAM_OK},\n' + _R7_END,
     ".tag = SCPI_TAG_SESSION, .tag", None),
    ("a `.tag` ahead of the pattern is REFUSED (#1353)",
     _R7_OPEN + _R7_LIVE
     + '    {.tag = SCPI_TAG_SESSION, .pattern = "SYST:B", .callback = CbB},\n'
     + _R7_END, ".tag = SCPI_TAG_SESSION, .pattern", None),
    ("a `.tag` that is not a SCPI_TAG_ name is REFUSED (#1353)",
     _R7_OPEN + _R7_LIVE
     + '    {.pattern = "SYST:B", .callback = CbB, .tag = OTHER_FLAG},\n'
     + _R7_END, ".tag = OTHER_FLAG", None),
    # #1401: SCPI_MAXP(<decimal>) is a .tag term.
    ("a gate tag OR-ed with `SCPI_MAXP(n)` is accepted (#1401)",
     _R7_OPEN + _R7_LIVE
     + '    {.pattern = "SYST:B", .callback = CbB, '
     '.tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},\n'
     + _R7_END, None, [("SYST:A", "CbA"), ("SYST:B", "CbB")]),
    ("`SCPI_MAXP(n)` alone is accepted (#1401)",
     _R7_OPEN + _R7_LIVE
     + '    {.pattern = "SYST:B", .callback = CbB, .tag = SCPI_MAXP(0)},\n'
     + _R7_END, None, [("SYST:A", "CbA"), ("SYST:B", "CbB")]),
    ("`SCPI_MAXP` with a non-literal argument is REFUSED (#1401)",
     _R7_OPEN + _R7_LIVE
     + '    {.pattern = "SYST:B", .callback = CbB, .tag = SCPI_MAXP(N)},\n'
     + _R7_END, ".tag = SCPI_MAXP(N)", None),
]


def run_r7_rows(registered_fn):
    """-> [failure]: the r7 rows judged by `registered_fn` (the real
    `registered`, or another revision's, or a mutant's)."""
    import tempfile
    bad = []
    for why, source, refusal, want in _R7_ROWS:
        with tempfile.TemporaryDirectory() as td:
            d = os.path.join(td, "services", "SCPI")
            os.makedirs(d)
            scpi_c = os.path.join(d, "SCPIInterface.c")
            with open(scpi_c, "w") as fh:
                fh.write(source)
            try:
                got = registered_fn(scpi_c)
            except SystemExit as exc:
                if refusal is None:
                    bad.append("%s: must be accepted, exited %s"
                               % (why, str(exc)[:160]))
                elif refusal not in str(exc):
                    bad.append("%s: exited without naming %r" % (why, refusal))
                continue
            if refusal is not None:
                bad.append("%s: must exit, was accepted as %r" % (why, got))
            elif got != want:
                bad.append("%s: accepted rows %r, want %r" % (why, got, want))
    return bad


def self_test():
    import tempfile
    failures, checks = [], 0

    for why, source, expect in _SELFTEST:
        with tempfile.TemporaryDirectory() as td:
            scpi_c = _write_tree(td, source)
            findings, _, refusals, stats = analyse(td, scpi_c)
            checks += 1
            failures.extend(_ck(why, sorted(p for p, _, _ in findings),
                                sorted(expect)))
            if refusals:
                failures.append("%s: unexpected refusals %r" % (why, refusals))
            # No synthetic case registers a callback it does not define, so
            # any unresolved entry here is a fixture bug, not a finding.
            if stats.get("unresolved"):
                failures.append("%s: unexpected unresolved callbacks %r"
                                % (why, stats["unresolved"]))

    for row in _SELFTEST_R3 + _SELFTEST_R4 + _SELFTEST_1352:
        checks += 1
        failures.extend(check_r3_row(row, *run_r3_row(row)))

    # Audit r1, finding 0/4: a registered non-query callback DEFINED NOWHERE
    # in the scan set must be reported as unanalysed, never skipped.
    with tempfile.TemporaryDirectory() as td:
        scpi_c = _write_tree(
            td, _TABLE % '    {.pattern = "SYST:GONE", .callback = CbElsewhere,},')
        findings, _, _, stats = analyse(td, scpi_c)
        checks += 2
        failures.extend(_ck("a callback defined nowhere is reported unresolved",
                            stats.get("unresolved"), [("SYST:GONE", "CbElsewhere")]))
        failures.extend(_ck("...and is NOT reported as a silent pass",
                            sorted(p for p, _, _ in findings), []))

    # The same, but as a QUERY: a '?' callback we cannot analyse is not this
    # gate's business, so it must NOT be reported.
    with tempfile.TemporaryDirectory() as td:
        scpi_c = _write_tree(
            td, _TABLE % '    {.pattern = "SYST:GONE?", .callback = CbElsewhere,},')
        _, _, _, stats = analyse(td, scpi_c)
        checks += 1
        failures.extend(_ck("an unresolved QUERY callback is not reported",
                            stats.get("unresolved"), []))

    # ---- vacuity: each of these MUST be refused ----
    with tempfile.TemporaryDirectory() as td:
        checks += 1
        problems = _require_scan_set([], td)
        failures.extend(_ck("an EMPTY scan set must be refused",
                            bool(problems), True))

    with tempfile.TemporaryDirectory() as td:
        d = os.path.join(td, "services", "SCPI")
        os.makedirs(d)
        only = os.path.join(d, "SCPIInterface.c")
        with open(only, "w") as fh:
            fh.write("/* no table */\n")
        checks += 1
        problems = _require_scan_set([only], td)
        failures.extend(_ck("a scan set missing SCPIStorageSD.c must be "
                            "refused", bool(problems), True))

    # A table the regex cannot read must exit, not silently drop the entry.
    with tempfile.TemporaryDirectory() as td:
        d = os.path.join(td, "services", "SCPI")
        os.makedirs(d)
        scpi_c = os.path.join(d, "SCPIInterface.c")
        with open(scpi_c, "w") as fh:
            fh.write('const scpi_command_t c[] = {\n'
                     '    {.pattern = SOME_MACRO, .callback = Cb,},\n'
                     '    {.pattern = NULL, .callback = NULL,},\n};\n')
        checks += 1
        try:
            registered(scpi_c)
            failures.append("an UNPARSEABLE table entry must exit, not be "
                            "dropped")
        except SystemExit:
            pass

    # r4 (audit r3 finding 4): a callback that is an EXPRESSION, not a bare
    # identifier, must exit -- `AUDIT_ENABLE ? AuditWriter : AuditQuiet`
    # used to parse as `AUDIT_ENABLE` and satisfy the completeness guard.
    for why, cb in (("a ternary callback", "AUDIT_ENABLE ? AuditWriter : AuditQuiet"),
                    ("a parenthesised-call callback", "Pick(1)"),
                    ("a cast callback", "(cb_t)Writer")):
        with tempfile.TemporaryDirectory() as td:
            d = os.path.join(td, "services", "SCPI")
            os.makedirs(d)
            scpi_c = os.path.join(d, "SCPIInterface.c")
            with open(scpi_c, "w") as fh:
                fh.write('const scpi_command_t c[] = {\n'
                         '    {.pattern = "SYST:AUDIT", .callback = %s,},\n'
                         '    {.pattern = NULL, .callback = NULL,},\n};\n' % cb)
            checks += 1
            try:
                registered(scpi_c)
                failures.append("%s must exit, not parse as a prefix" % why)
            except SystemExit:
                pass
    # ...and the anchored regex still accepts the three legal endings.
    for end in (",", " ,", "}", "\n,"):
        with tempfile.TemporaryDirectory() as td:
            d = os.path.join(td, "services", "SCPI")
            os.makedirs(d)
            scpi_c = os.path.join(d, "SCPIInterface.c")
            with open(scpi_c, "w") as fh:
                fh.write('const scpi_command_t c[] = {\n'
                         '    {.pattern = "SYST:A", .callback = CbA%s},\n'
                         '    {.pattern = NULL, .callback = NULL,},\n};\n'
                         % (end if end != "}" else "}" + ","))
            checks += 1
            try:
                failures.extend(_ck("anchored form %r still parses" % end,
                                    registered(scpi_c), [("SYST:A", "CbA")]))
            except SystemExit:
                failures.append("anchored form %r must parse" % end)

    # r5 (audit r4 finding 3): the NULL sentinel must be the COMPLETE
    # initializer. `.pattern = NULL ? "IGNORED" : "SYST:AUDIT"` begins with
    # the sentinel but is a live command; it used to be subtracted from the
    # completeness count and so vanished without a refusal.
    for why, entry in (
            ("a NULL-prefixed ternary pattern",
             '{.pattern = NULL ? "IGNORED" : "SYST:AUDIT", .callback = CbAudit,},'),
            ("a NULL-prefixed ternary pattern, spaced",
             '{ .pattern = NULL  ?  "IGNORED" : "SYST:AUDIT", .callback = CbAudit },'),
            ("a NULL-prefixed expression pattern",
             '{.pattern = NULL + 0, .callback = CbAudit,},')):
        with tempfile.TemporaryDirectory() as td:
            d = os.path.join(td, "services", "SCPI")
            os.makedirs(d)
            scpi_c = os.path.join(d, "SCPIInterface.c")
            with open(scpi_c, "w") as fh:
                # A genuine live row is present so the ZERO-rows guard cannot
                # satisfy this case; only the completeness guard can.
                fh.write('const scpi_command_t c[] = {\n'
                         '    {.pattern = "SYST:A", .callback = CbA,},\n'
                         '    %s\n'
                         '    {.pattern = NULL, .callback = NULL,},\n};\n' % entry)
            checks += 1
            try:
                registered(scpi_c)
                failures.append("%s must exit as an unparsed registration, "
                                "not be subtracted as a sentinel" % why)
            except SystemExit:
                pass
    # ...control: genuine terminators, in each legal spelling, still accepted.
    for why, term in (("terminator with trailing comma",
                       "{.pattern = NULL, .callback = NULL,},"),
                      ("terminator, spaced, no trailing comma",
                       "{ .pattern = NULL, .callback = NULL }"),
                      ("terminator, pattern last",
                       "{ .callback = NULL, .pattern = NULL }"),
                      ("terminator, newline after NULL",
                       "{.pattern = NULL\n, .callback = NULL}")):
        with tempfile.TemporaryDirectory() as td:
            d = os.path.join(td, "services", "SCPI")
            os.makedirs(d)
            scpi_c = os.path.join(d, "SCPIInterface.c")
            with open(scpi_c, "w") as fh:
                fh.write('const scpi_command_t c[] = {\n'
                         '    {.pattern = "SYST:A", .callback = CbA,},\n'
                         '    %s\n};\n' % term)
            checks += 1
            try:
                failures.extend(_ck("%s still accepted" % why,
                                    registered(scpi_c), [("SYST:A", "CbA")]))
            except SystemExit:
                failures.append("%s must be accepted" % why)

    # r6 (audit r5 findings 0/2): the completeness count must come from the
    # table's STRUCTURE. A POSITIONAL registration has no `.pattern` text, so
    # a count of that text still balanced and the command was never examined.
    # Each case keeps a live designated row so the zero-rows guard cannot
    # satisfy it; only the structural guard can.
    for why, entry in (
            ("a positional registration",
             '{"SYST:AUDIT", CbAudit},'),
            ("a positional registration with a nested brace",
             '{"SYST:AUDIT", {CbAudit}},'),
            ("a positional registration whose string contains a brace",
             '{"SYST:AUD}IT{", CbAudit},'),
            ("a positional registration, trailing comma, spaced",
             '{ "SYST:AUDIT" , CbAudit , },'),
            ("a macro-expanded registration (no brace at all)",
             'CMD("SYST:AUDIT", CbAudit),')):
        with tempfile.TemporaryDirectory() as td:
            d = os.path.join(td, "services", "SCPI")
            os.makedirs(d)
            scpi_c = os.path.join(d, "SCPIInterface.c")
            with open(scpi_c, "w") as fh:
                fh.write('const scpi_command_t scpi_commands[] = {\n'
                         '    {.pattern = "SYST:A", .callback = CbA,},\n'
                         '    %s\n'
                         '    {.pattern = NULL, .callback = NULL,},\n};\n'
                         % entry)
            checks += 1
            try:
                registered(scpi_c)
                failures.append("%s must exit as an unparsed registration"
                                % why)
            except SystemExit as exc:
                if "SYST:AUD" not in str(exc) and "CMD(" not in str(exc):
                    failures.append("%s exited without naming the entry"
                                    % why)
    # ...control: designated rows + the NULL terminator still pass, with and
    # without trailing commas, and a `}` inside a pattern string is no brace.
    for why, body in (
            ("designated rows and the terminator",
             '{.pattern = "SYST:A", .callback = CbA,},\n'
             '    {.pattern = "SYST:B", .callback = CbB,},\n'
             '    {.pattern = NULL, .callback = NULL,},'),
            ("rows without trailing commas, spaced terminator",
             '{ .pattern = "SYST:A", .callback = CbA },\n'
             '    { .pattern = "SYST:B", .callback = CbB },\n'
             '    { .pattern = NULL, .callback = NULL }'),
            ("a brace inside a pattern string",
             '{.pattern = "SYST:A}", .callback = CbA,},\n'
             '    {.pattern = "SYST:B", .callback = CbB,},\n'
             '    {.pattern = NULL, .callback = NULL,},')):
        with tempfile.TemporaryDirectory() as td:
            d = os.path.join(td, "services", "SCPI")
            os.makedirs(d)
            scpi_c = os.path.join(d, "SCPIInterface.c")
            with open(scpi_c, "w") as fh:
                fh.write('const scpi_command_t scpi_commands[] = {\n'
                         '    %s\n};\n' % body)
            checks += 1
            try:
                got = registered(scpi_c)
                failures.extend(_ck("%s still accepted" % why, len(got), 2))
            except SystemExit:
                failures.append("%s must be accepted" % why)

    # r7: the table allowlist, by behaviour.
    checks += len(_R7_ROWS)
    failures.extend(run_r7_rows(registered))

    # The allowlist's own rules.
    with tempfile.TemporaryDirectory() as td:
        p = os.path.join(td, "allow.txt")
        with open(p, "w") as fh:
            fh.write("# comment\nSYST:A\tCbA\t#1274\nSYST:B\tCbB\tnope\n")
        allow, problems = read_allow(p)
        checks += 2
        failures.extend(_ck("a well-formed allowlist line is read",
                            ("SYST:A", "CbA") in allow, True))
        failures.extend(_ck("an allowlist line without an issue ref is a "
                            "problem", bool(problems), True))
        p = os.path.join(td, "external.txt")
        with open(p, "w") as fh:
            fh.write("a/b.c:12\tmemset\t#1274\na/b.c\tmemset\t#1274\n")
        ext, problems = read_external(p)
        checks += 2
        failures.extend(_ck("a well-formed external line is read",
                            ("a/b.c", 12, "memset") in ext, True))
        failures.extend(_ck("an external line without a line number is a "
                            "problem", bool(problems), True))

    # The pointer-argument extractor, directly: the one rule whose absence is
    # a false negative rather than a noisy failure.
    checks += 2
    by_name = {"Writer": [("f.c", "Writer")]}
    failures.extend(_ck("a bare function argument is found",
                        _pointer_arguments("Runner(ctx, Writer);", by_name),
                        {"Writer"}))
    failures.extend(_ck("an address-of function argument is found",
                        _pointer_arguments("Runner(ctx, &Writer);", by_name),
                        {"Writer"}))

    # The callee normaliser, directly: a cast must stay a cast.
    checks += 3
    is_type = lambda n: n in ("uint32_t", "MyType")   # noqa: E731
    failures.extend(_ck("`(f)(x)` becomes a call of f",
                        normalise_callees("(f)(x);", is_type).split(),
                        ["f", "(x);"]))
    failures.extend(_ck("`(uint32_t)(x)` stays a cast",
                        normalise_callees("y = (uint32_t)(x);", is_type),
                        "y = (uint32_t)(x);"))
    failures.extend(_ck("`g(a)(b)`'s argument list is not unwrapped",
                        normalise_callees("g(a)(b);", is_type), "g(a)(b);"))

    for msg in failures:
        print("  - %s" % msg)
    print("scpi_nonquery_write self-test: %s (%d failure(s); %d check(s))"
          % ("all cases pass" if not failures else "FAILED",
             len(failures), checks))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
