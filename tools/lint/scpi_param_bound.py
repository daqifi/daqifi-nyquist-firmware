#!/usr/bin/env python3
"""#1401: every SCPI command row declares the most parameters its callback can
read, and that number is pinned to the code.

WHY. libscpi runs a command's callback first and raises -108 "Parameter not
allowed" for unread parameters only after it returns (parser.c,
processCommand). A setter that reads and stages its first value has already
changed state when the error arrives: `LAN:ADDRess "1.2.3.4","x"` staged the
address, then answered -108. SCPI_DispatchEnter (SCPIInterface.c) now refuses
a unit with more parameters than its row's SCPI_MAXP(n) BEFORE the callback
runs, using libscpi's own count of the unit (parser_state.numberOfParameters).

A wrong n is worse than the bug it fixes: too small refuses a VALID command.
So n is not hand-written. This checker computes, for every row, an UPPER BOUND
on the parameters its callback can read, and requires the row's declared n to
equal it. An upper bound never refuses a unit the callback could read; at
worst it is lenient on one branch of a branchy callback. In particular a probe
for an extra parameter (SCPILAN.c's spi_RejectTrailingParam and
SCPI_LANNoFurtherParameter, SD:GET's) counts as a read, so such a row is
allowed exactly one more and the probe keeps answering with its own error.

THE BOUND -- FAIL-CLOSED. Every parameter a callback reads goes through
libscpi's SCPI_Parameter (each SCPI_Param* reader calls it). The checker
models a small part of C exactly and refuses to guess at the rest (Graph):

  bound(f) = (calls to SCPI_Parameter in f)
           + for each direct call in f to a READER g: bound(g)
           + for each reader B passed to a runner (SCPI_MemRunClaimed(context,
             Body, ...)): bound(B) x the times the runner can call it

where a READER is a function whose body (macros expanded) names
SCPI_Parameter, raw program data or another reader. A macro is expanded when
it names a reader in its definition or arguments, or when it holds a loop or
goto that can repeat code outside its own text (`for (...)` left open for the
statement after it); `do { ... } while (0)` cannot, and stays unexpanded. Every other function
reads 0. The context counts only as BARE names: a reader's scpi_t* parameter
given anything else -- an alias, a cast, a stored copy, a member, a
conditional -- is not modelled.

UNANALYSABLE -- the row needs a person: list it in
scpi_param_bound-unchecked.txt with a reason, either as `PATTERN` (no
SCPI_MAXP, so an over-long unit reaches its callback as before #1401) or as
`PATTERN = n` (a reviewed maximum the row must declare, no more than
SCPI_MAXP_LIMIT, which is all .tag's four bits can hold) -- when its call
graph holds anything outside the model: a read in a loop (a do/while
condition and a backward goto included), recursion through a reader, an unmodelled use of the context, a
reader's address taken other than as a countable runner argument, a call
through a command's `callback`, or a macro that cannot be expanded exactly.

THE CENSUS runs first (census()): a lexical, fail-closed scan that refuses
the preprocessor and table shapes the model would otherwise have to learn --
a #define that renames a statement keyword, names the parameter API outside
libscpi or aliases a reader; any identifier `##` in a macro SCPI code
invokes; a second scpi_command_t table; a context handed to anything but a
function the bound can follow (reviewed: libscpi's transport interface,
memset/memcpy/memmove, the dispatcher). It reads only the SCPI translation
units and the headers they include.

REFUSED for the whole table, because the model rests on them:
  - a SCPI_Parameter call whose first argument is not its function's
    context, and SCPI_Parameter's own address taken anywhere;
  - a reader's address taken anywhere outside the command table and a
    countable runner argument, unless scpi_param_bound-addr.txt lists it
    with a reviewed reason;
  - a command's `callback` used other than by comparing it, or any
    `callback` member called with a context (outside libscpi's
    dispatcher), and `.callback = X` naming a reader outside the command
    table itself;
  - a file not read as C that names a reader, SCPI_Parameter, raw program
    data, scpi_t or the command table;
  - a callback whose call graph reads libscpi's raw program data
    (lex_state, programData, cmd_raw, scpiLex_*, scpiParser_*) and is not
    listed, with a reason, in scpi_param_bound-raw.txt.

Sources are the files the build compiles (configurations.xml <itemPath>) and
every header under firmware/src that names scpi_t, read through
cdef.compiler_view (splices, comments and literals handled the one way every
lint here handles them). Several definitions of one name (board variants, #if
branches) take the LARGEST bound.

Usage:
    python3 tools/lint/scpi_param_bound.py            # check
    python3 tools/lint/scpi_param_bound.py --write    # set every row's SCPI_MAXP
    python3 tools/lint/scpi_param_bound.py --list     # every row's bound
    python3 tools/lint/scpi_param_bound.py --self-test
"""
import glob
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import cdef  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
SCPI_C = os.path.join(REPO, "firmware", "src", "services", "SCPI",
                      "SCPIInterface.c")
GATE_H = os.path.join(REPO, "firmware", "src", "services", "SCPI",
                      "SCPIGateValue.h")
UNCHECKED = os.path.join(HERE, "scpi_param_bound-unchecked.txt")
RAW = os.path.join(HERE, "scpi_param_bound-raw.txt")
ADDR = os.path.join(HERE, "scpi_param_bound-addr.txt")

PRIMITIVE = "SCPI_Parameter"
# A registered placeholder: it logs "'<pattern>' is registered but not
# implemented" and answers -200 (#806), reading and changing nothing. Its row
# carries NO maximum, so every spelling of it, extra parameters included,
# keeps that documented answer -- the reason for #1401 (state changed before
# the -108) cannot arise in a callback that changes nothing.
PLACEHOLDER = "SCPI_NotImplemented"
# libscpi's dispatcher: it runs a row's callback through `cmd->callback`, so
# it can read whatever any row reads. A reader by fiat; reaching it from a
# callback (a re-entrant dispatch) is unbounded.
DISPATCHER = "processCommand"
# A command's callback is reachable only through a scpi_command_t, which code
# gets only by naming one of these. In a function that does, a `callback`
# member may be compared (`== X`, `!= NULL`) and nothing else -- except the
# dispatcher's own call. Copying it out would let a later call through the
# copy read parameters the bound does not count.
TABLE_TOKENS = frozenset(("scpi_command_t", "scpi_commands", "cmdlist",
                          "param_list"))
RAW_ACCESS = re.compile(r"\b(lex_state|programData|cmd_raw|scpiLex_\w+|"
                        r"scpiParser_\w+)\b")
KEYWORDS = frozenset(("if", "for", "while", "switch", "return", "sizeof",
                      "do", "else", "case", "_Static_assert", "defined"))

# One canonical, single-line table row. Anything else is refused.
ROW = re.compile(
    r'^(?P<lead>[ \t]*\{[ \t]*\.pattern[ \t]*=[ \t]*"(?P<pat>[^"]+)"[ \t]*,'
    r'[ \t]*\.callback[ \t]*=[ \t]*(?P<cb>[A-Za-z_]\w*))'
    r'(?:[ \t]*,[ \t]*\.tag[ \t]*=[ \t]*(?P<tag>[^,}\n]+?))?[ \t]*,?[ \t]*\}'
    r'[ \t]*,'
    r'(?P<trail>[ \t]*(?://[^\r\n]*|/\*(?:(?!\*/)[^\r\n])*\*/[ \t]*)?)'
    r'(?=\r?$)',
    re.M)
MAXP_TOKEN = re.compile(r"SCPI_MAXP\(\s*(\d+)\s*\)")
# C reads a leading-zero integer literal as OCTAL (`010` is 8), int() as
# decimal: such a maximum is refused rather than misread (#1442 r7).
OCTAL_LITERAL = re.compile(r"0\d")
MACRO_INDIRECT_CALL = re.compile(
    r"\bcmdlist\b|(?:->|\.)\s*[A-Za-z_]\w*\s*(?:\[[^\]]*\]\s*)?\)*\s*\(")
GATE_TOKEN = re.compile(r"SCPI_TAG_[A-Z_]+")
TABLE_OPEN = "static const scpi_command_t scpi_commands[] = {"


class Refused(Exception):
    pass


def maxp_limit(gate_h_text):
    m = re.search(r"#\s*define\s+SCPI_MAXP_LIMIT\s+(\d+)", gate_h_text)
    if not m:
        raise Refused("SCPI_MAXP_LIMIT not found in SCPIGateValue.h")
    if OCTAL_LITERAL.match(m.group(1)):
        raise Refused("SCPI_MAXP_LIMIT %s is a leading-zero (octal) literal"
                      % m.group(1))
    return int(m.group(1))


# ---------------------------------------------------------------------------
# sources
# ---------------------------------------------------------------------------
def compiled_sources(repo=REPO):
    xml_path = os.path.join(repo, "firmware", "daqifi.X", "nbproject",
                            "configurations.xml")
    with open(xml_path, encoding="utf-8") as fh:
        xml = fh.read()
    base = os.path.join(repo, "firmware", "daqifi.X")
    files = set()
    for p in re.findall(r"<itemPath>([^<]+\.c)</itemPath>", xml):
        files.add(os.path.normpath(os.path.join(base, p)))
    if len(files) < 50:
        raise Refused("configurations.xml lists only %d compiled .c files; "
                      "refusing to judge a partial tree" % len(files))
    for h in glob.glob(os.path.join(repo, "firmware", "src", "**", "*.h"),
                       recursive=True):
        files.add(os.path.normpath(h))
    out = {}
    for f in sorted(files):
        if not os.path.exists(f):
            raise Refused("configurations.xml lists %s, which does not exist"
                          % os.path.relpath(f, repo))
        with open(f, encoding="utf-8", errors="replace") as fh:
            out[os.path.relpath(f, repo)] = fh.read()
    return out


# ---------------------------------------------------------------------------
# the call graph
# ---------------------------------------------------------------------------
def _close_paren(code, open_i):
    depth = 0
    for j in range(open_i, len(code)):
        if code[j] == "(":
            depth += 1
        elif code[j] == ")":
            depth -= 1
            if depth == 0:
                return j
    return -1


def _split_args(args):
    out, depth, cur = [], 0, []
    for c in args:
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        if c == "," and depth == 0:
            out.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
    out.append("".join(cur).strip())
    return out


_STMT_KEYWORDS = re.compile(r"(?:for|while|do|if|switch|else)\b")


def _stmt_end(body, k):
    """End of the single statement starting at `k` (a braceless loop body).
    A nested control statement is not parsed: the span runs to the end of the
    function, which can only make a bound unbounded -- the safe direction."""
    if _STMT_KEYWORDS.match(body, k):
        return len(body)
    depth = 0
    for j in range(k, len(body)):
        c = body[j]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth < 0:
                return j
        elif c == ";" and depth == 0:
            return j + 1
    return len(body)


def _loop_spans(body):
    """(start, end) of every region that can execute more than once: a
    for/while/do body, braced or not, and the stretch a BACKWARD goto
    re-enters. Where the extent is unclear the span runs to the end of the
    function -- over-approximating a loop can only make a bound unbounded."""
    spans = []
    # The `while (c)` that CLOSES a braced `do { ... }` is not a loop header:
    # the do's own span covers it.
    do_tails = set()
    for m in re.finditer(r"\bdo\b\s*\{", body):
        end = cdef.match_brace(body, m.end() - 1)
        t = re.match(r"\s*while\b", body[end:]) if end else None
        if t:
            do_tails.add(end + t.end() - len("while"))
    for m in re.finditer(r"\b(for|while)\s*\(", body):
        if m.start() in do_tails:
            continue
        close = _close_paren(body, m.end() - 1)
        if close < 0:
            spans.append((m.start(), len(body)))
            continue
        k = close + 1
        while k < len(body) and body[k] in " \t\r\n":
            k += 1
        if k < len(body) and body[k] == "{":
            end = cdef.match_brace(body, k) or len(body)
        else:
            end = _stmt_end(body, k)
        spans.append((m.start(), end))
    for m in re.finditer(r"\bdo\b\s*", body):
        if m.end() < len(body) and body[m.end()] == "{":
            end = cdef.match_brace(body, m.end()) or len(body)
            # `do { ... } while (0)` -- the macro idiom -- runs once.
            if re.match(r"\s*\}?\s*while\s*\(\s*0\s*\)", body[end:end + 40]):
                continue
            # The condition runs once per pass too (codex r4).
            t = re.match(r"\s*while\s*\(", body[end:])
            if t:
                close = _close_paren(body, end + t.end() - 1)
                end = close + 1 if close > 0 else len(body)
        else:
            end = len(body)     # braceless do: the body is not parsed
        spans.append((m.start(), end))
    # A computed goto (`goto *p;`, GNU C) can jump anywhere a label's address
    # was taken: its extent is unknowable, so the whole body may repeat
    # (#1442 r7 -- it used to be ignored, certifying a finite bound).
    if re.search(r"\bgoto\s*\*", body):
        spans.append((0, len(body)))
    for m in re.finditer(r"\bgoto\s+([A-Za-z_]\w*)\s*;", body):
        label = re.search(r"(?<![\w:?])\b%s\s*:(?!:)" % m.group(1), body)
        if label is None:
            spans.append((0, len(body)))
        elif label.start() < m.start():
            spans.append((label.start(), m.end()))
    return spans


def _scpi_params(params):
    """Names of the scpi_t* parameters in a parameter-list text."""
    return set(re.findall(
        r"\bscpi_t\s*\*\s*(?:const\s+)?([A-Za-z_]\w*)\s*(?:,|$)",
        params or ""))


def _param_names(params):
    """Positional parameter names (None where a slot has no name)."""
    names = []
    for p in _split_args(params or ""):
        m = re.search(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)", p)
        if m:
            names.append(m.group(1))
            continue
        m = re.search(r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\]\s*)*$", p)
        names.append(m.group(1) if m and m.group(1) not in ("void", "const")
                     and len(p.split()) + p.count("*") > 1 else None)
    return names


def _fnptr_params(params):
    """Names of function-pointer parameters: `T (*name)(...)`, or a typedef'd
    pointer whose type name ends _fn / _cb / _body_t."""
    return (set(re.findall(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)", params or "")) |
            set(re.findall(r"\b\w+_(?:fn|cb|body_t)\s+([A-Za-z_]\w*)"
                           r"\s*(?:,|$)", params or "")))


_IDENT = re.compile(r"[A-Za-z_]\w*")
LOOP_KEYWORDS = frozenset(("for", "while", "do", "goto"))
MAX_EXPANSIONS = 64


def _paren_tree(code):
    """({open: close}, innermost open paren index at each position or -1)."""
    match, inner, stack = {}, [-1] * len(code), []
    for j, c in enumerate(code):
        if c == "(":
            stack.append(j)
        inner[j] = stack[-1] if stack else -1
        if c == ")" and stack:
            match[stack.pop()] = j
    return match, inner


def _callee(code, o):
    """What the parenthesis at `o` calls: ('name', n), ('member', m),
    ('indirect', None) for `)(` / `](`, or (None, None) when it is not a
    call (grouping, a cast, a keyword's condition)."""
    pre = code[:o].rstrip()
    m = re.search(r"([A-Za-z_]\w*)$", pre)
    if m:
        if m.group(1) in KEYWORDS:
            return (None, None)
        before = pre[:m.start()].rstrip()
        if before.endswith("->") or before.endswith("."):
            return ("member", m.group(1))
        return ("name", m.group(1))
    if pre.endswith(")") or pre.endswith("]"):
        return ("indirect", None)
    return (None, None)


def _arg_at(code, o, c, p):
    """(position, text) of the argument of the call (o, c) that holds `p`."""
    depth, k, start = 0, 0, o + 1
    for j in range(o + 1, c):
        ch = code[j]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "," and depth == 0:
            if start <= p < j:
                return k, code[start:j].strip()
            k, start = k + 1, j + 1
    return k, code[start:c].strip()


def _unparen(a):
    """`a` less wrapping parentheses -- and nothing else (not a cast, not &)."""
    a = a.strip()
    while a.startswith("(") and _close_paren(a, 0) == len(a) - 1:
        a = a[1:-1].strip()
    return a


def _is_member(code, p):
    pre = code[:p].rstrip()
    return pre.endswith("->") or pre.endswith(".")


def _is_called(code, end):
    return code[end:end + 200].lstrip().startswith("(")


class Graph(object):
    """FAIL-CLOSED. The bound is exact for a small, checkable model, and every
    construct outside it makes the row unbounded -- it is never guessed at.

    READERS. A function is a READER when its body -- macros expanded, as
    the preprocessor would -- names SCPI_Parameter, libscpi's raw program
    data (RAW_ACCESS), or another reader. Nothing else can consume a
    parameter, so a function that is not a reader reads 0, whatever it is
    passed or stores.

    THE CONTEXT. In a function: its scpi_t* parameters, and any parameter in
    a position some caller passes one of ITS context names in, as a bare
    argument (parentheses allowed; no cast, no &, no arithmetic).

    THE MODEL. In a reader reached from a row's callback, each mention of a
    reader must be one of
      - a direct call, whose context-position arguments are BARE context
        names of the caller -- counted, with the callee's own bound;
      - a bare argument to a defined runner whose function-pointer parameter
        at that position is only ever called, never in a loop -- counted
        once per such call (fnptr_mult).
    Anything else is UNBOUNDED: the address of a reader taken any other way
    (`&Reader`, a cast, a table, a store), a reader's scpi_t* parameter given
    anything but a bare context name (an alias, a stored copy, a cast, a
    member, a global), a read or a reading call in a loop (a backward goto
    included), recursion through a reader, a call through a `callback`
    member, the context given bare to a function that is not defined, a
    macro that cannot be expanded exactly (several definitions, # or ##,
    varargs). What the context is stored into, compared with or cast to
    does not matter: a read through a copy has to hand that copy to a
    reader, and that hand-off is the unmodelled use refused above.

    The model rests on two facts the checker also pins, as problems for the
    whole table: SCPI_Parameter is only ever called with a context name, and
    no reader's address is taken anywhere outside the command table and a
    runner argument (scpi_param_bound-addr.txt lists the reviewed
    exceptions, each a function that runs in its own task or on later
    input, never inside a command's callback).
    """

    def __init__(self, sources, addr_ok=()):
        self.addr_ok = set(addr_ok)
        self.defs = {}          # name -> [[file, body, params]]
        self.macros = {}        # name -> [(params or None, body)]
        self.problems = []
        self.skipped = []
        self.file_scope = {}    # file -> code outside every function body
        for path, text in sources.items():
            try:
                view = cdef.compiler_view(text)
            except cdef.AmbiguousDefinition as exc:
                # This file's functions are absent from the graph. That is
                # sound only while the file names nothing that can read
                # (global_problems checks its tokens).
                self.skipped.append((path, str(exc)[:80],
                                     set(_IDENT.findall(cdef.mask(text)))))
                continue
            outside = list(view.code)
            for name, start, end in view.spans:
                params = cdef.parameters_before(view.code, start)
                self.defs.setdefault(name, []).append(
                    [path, view.code[start:end], params])
                outside[start:end] = " " * (end - start)
            self.file_scope[path] = "".join(outside)
            for m in re.finditer(r"^[ \t]*#[ \t]*define[ \t]+(\w+)"
                                 r"(\(([^)]*)\))?([^\n]*)", view.matchmask,
                                 re.M):
                if m.group(2) is None:
                    mparams = None
                elif m.group(3).strip():
                    mparams = tuple(p.strip() for p in m.group(3).split(","))
                else:
                    mparams = ()
                d = (mparams, m.group(4).strip())
                lst = self.macros.setdefault(m.group(1), [])
                if d not in lst:
                    lst.append(d)
        # Macros that can paste: a ## in a definition, or a use of such a
        # macro. Only these can build a reader's name (_pastes_reader).
        self.paste_macros = {n for n, ds in self.macros.items()
                             if any("##" in b for _p, b in ds)}
        grew = True
        while grew:
            grew = False
            for n, ds in self.macros.items():
                if n not in self.paste_macros and any(
                        set(_IDENT.findall(b)) & self.paste_macros
                        for _p, b in ds):
                    self.paste_macros.add(n)
                    grew = True
        self.addr_memo = {}
        self._paste_memo, self._prefixes, self._prefix_size = {}, set(), -1
        self._find_readers()
        self.bad = {}           # (fn, i) -> why its body cannot be modelled
        for fn in self.readers:
            for i, entry in enumerate(self.defs[fn]):
                entry[1], why = self._expand(entry[1])
                if why:
                    self.bad[(fn, i)] = why
        self.ctx = {}
        for fn, entries in self.defs.items():
            for i, (_p, _b, params) in enumerate(entries):
                self.ctx[(fn, i)] = set(_scpi_params(params))
        self._propagate()
        self.memo = {}

    # -- macros --------------------------------------------------------------
    def _macro_tokens(self, name, seen):
        out = set()
        if name in seen:
            return out
        seen.add(name)
        for _params, body in self.macros.get(name, ()):
            for t in _IDENT.findall(body):
                out.add(t)
                if t in self.macros:
                    out |= self._macro_tokens(t, seen)
        return out

    def _reads(self, tokens):
        return (PRIMITIVE in tokens or bool(tokens & self.readers) or
                any(RAW_ACCESS.match(t) for t in tokens))

    def _pastes_reader(self, code, active=frozenset()):
        """True when a `##` in a macro invoked in `code` (or in a macro those
        expand to) could build a reader's name: its LEFT operand -- a literal
        identifier, or the argument a parameter stands for -- is a proper
        prefix of a reader's name. The left fragment of a pasted name is always
        such a prefix, so this misses none.

        EVERY invocation is inspected with its own arguments, and a nested
        macro is scanned with the invoking macro's arguments SUBSTITUTED for
        its parameters, as the preprocessor does, so CAT2(a, b) -> CAT(a, b)
        sees the outer arguments (codex r4). An argument's object-like macros
        add their tokens too (an over-approximation: ## does not expand them,
        but an argument passed through a second macro is expanded first)."""
        if len(active) > 16:
            return True         # deeper than the model follows: refuse
        # The reader set only GROWS while readers are found, so a result is
        # valid for as long as its size is unchanged.
        size = len(self.readers)
        if self._prefix_size != size:
            self._prefixes = {n[:i] for n in self.readers | {PRIMITIVE}
                              for i in range(1, len(n))}
            self._prefix_size = size
        key = (code, size, active)
        if key not in self._paste_memo:
            self._paste_memo[key] = self._pastes_reader_scan(code, active)
        return self._paste_memo[key]

    def _pastes_reader_scan(self, code, active):
        def prefix(frags):
            return bool(frags & self._prefixes)
        for m in _IDENT.finditer(code):
            name = m.group(0)
            # A macro is not re-expanded inside its own expansion (C11
            # 6.10.3.4p2), so the chain being expanded is skipped.
            if name not in self.paste_macros or name in active:
                continue
            k = m.end()
            while k < len(code) and code[k] in " \t\r\n":
                k += 1
            close = _close_paren(code, k) if code[k:k + 1] == "(" else -1
            args = _split_args(code[k + 1:close]) if close > 0 else []
            for mparams, mbody in self.macros[name]:
                for left in re.findall(r"([A-Za-z_]\w*)\s*##", mbody):
                    if mparams and left in mparams:
                        i = mparams.index(left)
                        arg = args[i] if i < len(args) else " ".join(args)
                        frags = set(_IDENT.findall(arg))
                        for t in list(frags):
                            if t in self.macros and all(
                                    p is None for p, _b in self.macros[t]):
                                frags |= self._macro_tokens(t, set())
                    else:
                        frags = {left}
                    if prefix(frags):
                        return True
                sub = mbody
                if mparams:
                    def put(mm, mparams=mparams, args=args):
                        i = mparams.index(mm.group(0))
                        return args[i] if i < len(args) else ""
                    sub = re.sub(r"\b(?:%s)\b" % "|".join(
                        re.escape(p) for p in mparams if p), put, mbody)
                if self._pastes_reader(sub, active | {name}):
                    return True
        return False

    def _addr_kind(self, name, seen=None):
        """How macro `name` can yield a reader's NAME uncalled: "bare" when a
        definition names a reader (or such a macro) other than by calling it
        -- any use is then an address-take; "tail" when an object-like
        definition ENDS in one, so a use is a call only if `(` follows it
        (`#define READ_INT SCPI_ParamInt32`, codex r4); else None."""
        if seen is None:
            if name not in self.addr_memo:
                self.addr_memo[name] = self._addr_kind(name, set())
            return self.addr_memo[name]
        if name in seen or name not in self.macros:
            return None
        seen.add(name)
        worst = None
        for mparams, mbody in self.macros[name]:
            for m in _IDENT.finditer(mbody):
                t = m.group(0)
                sub = self._addr_kind(t, seen) if t in self.macros else None
                if t not in self.readers and t != PRIMITIVE and sub is None:
                    continue
                if _is_member(mbody, m.start()):
                    continue
                if sub != "bare" and _is_called(mbody, m.end()):
                    continue
                if mparams is None and sub != "bare" and \
                        m.end() == len(mbody.rstrip()):
                    worst = worst or "tail"
                else:
                    return "bare"
        return worst

    def _macro_addr(self, code, m):
        """True when the macro invoked at match `m` in `code` yields a
        reader's name uncalled -- an address-take the model cannot see."""
        name = m.group(0)
        if name not in self.macros:
            return False
        kind = self._addr_kind(name)
        if kind is None and name not in self.paste_macros:
            return False
        if kind == "bare":
            return True
        k = m.end()
        while k < len(code) and code[k] in " \t\r\n":
            k += 1
        close = _close_paren(code, k) if code[k:k + 1] == "(" else -1
        if kind == "tail":
            return not _is_called(code, m.end())
        end = close + 1 if close > 0 else m.end()
        if not self._pastes_reader(code[m.start():end]):
            return False
        # Paste the expansion one level, as the preprocessor does, and ask of
        # every reader name it forms whether it is called -- inside the body
        # (`a##b(context, ...)`), or by a `(` after the invocation when the
        # name ends the expansion. A name the one level does not form (a
        # deeper macro builds it) is refused: we cannot see how it is used.
        args = _split_args(code[k + 1:close]) if close > 0 else []
        names = self.readers | {PRIMITIVE}
        for mparams, mbody in self.macros[name]:
            sub = mbody
            if mparams:
                def put(mm, mparams=mparams, args=args):
                    i = mparams.index(mm.group(0))
                    return args[i] if i < len(args) else ""
                sub = re.sub(r"\b(?:%s)\b" % "|".join(
                    re.escape(p) for p in mparams if p), put, mbody)
            exp = re.sub(r"\s*##\s*", "", sub).rstrip()
            hits = [h for h in _IDENT.finditer(exp) if h.group(0) in names]
            if not hits:
                return True
            for h in hits:
                if _is_called(exp, h.end()):
                    continue
                if h.end() == len(exp) and _is_called(code, end):
                    continue
                return True
        return False

    def _contained(self, name, seen=None):
        """True when no definition of macro `name` (or of a macro it uses) can
        repeat code OUTSIDE its own text: no goto, and every loop's body ends
        inside the definition (`do { ... } while (0)`, `while (c) { ... }`),
        unlike `for (...)` left open for the statement after the call."""
        seen = set() if seen is None else seen
        if name in seen:
            return True
        seen.add(name)
        for _params, mbody in self.macros.get(name, ()):
            if re.search(r"\bgoto\b", mbody):
                return False
            # Every loop keyword must sit in a loop that ENDS inside the
            # definition -- a bare `while` (#define WHILE while, codex r5) or
            # an open `for (...)` repeats the caller's code.
            end = len(mbody.rstrip())
            spans = _loop_spans(mbody)
            for k in re.finditer(r"\b(?:for|while|do)\b", mbody):
                if re.match(r"while\s*\(\s*0\s*\)", mbody[k.start():]) and \
                        re.search(r"\}\s*$", mbody[:k.start()]):
                    continue        # the tail of do { ... } while (0)
                if re.match(r"do\s*\{", mbody[k.start():]):
                    close = cdef.match_brace(mbody, mbody.index("{", k.start()))
                    if close and re.match(r"\s*while\s*\(\s*0\s*\)",
                                          mbody[close:]):
                        continue    # do { ... } while (0): runs once
                # Contained: the loop ends before the definition does, or
                # ends WITH it on a closed body (`}` or `;`). A loop ending
                # on `)` -- an open `for (...)` -- takes the caller's code.
                if not any(s0 <= k.start() < e and
                           (e < end or mbody[end - 1] in "};")
                           for s0, e in spans):
                    return False
            for t in set(_IDENT.findall(mbody)):
                if t in self.macros and not self._contained(t, seen):
                    return False
        return True

    def _expand(self, body, extra=frozenset()):
        """`body` with every macro invocation expanded as the preprocessor
        does when it names a reader (or a name in `extra`) in its definition
        or its arguments, or carries a loop or goto (LOOP_KEYWORDS) -- which
        can repeat the code AROUND it (codex r3). So an argument used twice is
        read twice and a loop is a loop.
        -> (body, None) or (body, why) when that cannot be done exactly."""
        for _ in range(MAX_EXPANSIONS):
            hit = None
            for m in _IDENT.finditer(body):
                name = m.group(0)
                if name not in self.macros or _is_member(body, m.start()):
                    continue
                k = m.end()
                while k < len(body) and body[k] in " \t\r\n":
                    k += 1
                close = _close_paren(body, k) if body[k:k + 1] == "(" else -1
                args = body[k:close + 1] if close > 0 else ""
                mt = self._macro_tokens(name, set())
                if self._reads(mt | set(_IDENT.findall(args))) or \
                        (mt & LOOP_KEYWORDS and not self._contained(name)) or \
                        (mt | set(_IDENT.findall(args))) & extra or \
                        self._pastes_reader(body[m.start():close + 1]
                                            if close > 0 else name):
                    hit = (m, k, close)
                    break
            if hit is None:
                return body, None
            m, k, close = hit
            name = m.group(0)
            if name in self.defs:
                return body, "%s is both a macro and a function" % name
            defs = self.macros[name]
            if len(defs) != 1:
                return body, "macro %s has %d definitions" % (name, len(defs))
            mparams, mbody = defs[0]
            # `"..." in mparams` alone missed GNU's NAMED variadic `args...`
            # (#1442 r8): any formal ending in ... is varargs.
            if "#" in mbody or (mparams and any(p.endswith("...")
                                                for p in mparams)):
                return body, "macro %s uses #, ## or varargs" % name
            if mparams is None:
                body = body[:m.start()] + " " + mbody + " " + body[m.end():]
                continue
            if close < 0:
                return body, "macro %s is not invoked with (...)" % name
            args = _split_args(body[k + 1:close])
            if args == [""] and not mparams:
                args = []
            if len(args) != len(mparams):
                return body, "macro %s: %d arguments for %d parameters" % (
                    name, len(args), len(mparams))
            sub = dict(zip(mparams, args))
            text = _IDENT.sub(lambda t: sub.get(t.group(0), t.group(0)),
                              mbody)
            body = body[:m.start()] + " " + text + " " + body[close + 1:]
        return body, "more than %d macro expansions" % MAX_EXPANSIONS

    # -- the graph -------------------------------------------------------------
    def _find_readers(self):
        def tokens(fn, body):
            ts = set(_IDENT.findall(body))
            for t in list(ts):
                if t in self.macros:
                    ts |= self._macro_tokens(t, set())
            # A reviewed address-take (scpi_param_bound-addr.txt) does not
            # make its taker a reader -- unless the taker also CALLS it.
            for t in list(ts):
                if "%s %s" % (fn, t) in self.addr_ok and \
                        not re.search(r"\b%s\s*\(" % re.escape(t), body):
                    ts.discard(t)
            return ts
        toks = {fn: [tokens(fn, b) for _p, b, _q in entries]
                for fn, entries in self.defs.items() if fn != PRIMITIVE}
        self.readers = {DISPATCHER} if DISPATCHER in toks else set()
        changed = True
        while changed:
            changed = False
            for fn, tl in toks.items():
                if fn not in self.readers and (
                        any(self._reads(t) for t in tl) or any(
                            self._pastes_reader(b)
                            for _p, b, _q in self.defs[fn])):
                    self.readers.add(fn)
                    changed = True

    def _propagate(self):
        """A parameter is a context where some caller passes one of ITS
        context names there, bare. To a fixed point."""
        changed = True
        while changed:
            changed = False
            for fn, entries in self.defs.items():
                for i, (_p, body, _q) in enumerate(entries):
                    own = self.ctx[(fn, i)]
                    if not own:
                        continue
                    match, inner = _paren_tree(body)
                    for m in _IDENT.finditer(body):
                        o = inner[m.start()]
                        if m.group(0) not in own or o < 0 or o not in match:
                            continue
                        kind, name = _callee(body, o)
                        if kind != "name" or name not in self.defs:
                            continue
                        k, a = _arg_at(body, o, match[o], m.start())
                        if _unparen(a) != m.group(0):
                            continue
                        for j, entry in enumerate(self.defs[name]):
                            names = _param_names(entry[2])
                            if k < len(names) and names[k] and \
                                    names[k] not in self.ctx[(name, j)]:
                                self.ctx[(name, j)].add(names[k])
                                changed = True

    def ctx_positions(self, fn):
        if fn == PRIMITIVE:
            return {0}
        out = set()
        for j, (_p, _b, params) in enumerate(self.defs.get(fn, ())):
            for k, n in enumerate(_param_names(params)):
                if n and n in self.ctx[(fn, j)]:
                    out.add(k)
        return out

    def fnptr_mult(self, fn):
        """How many times a function passed to `fn` can run per call of `fn`:
        the most direct invocations of its function-pointer parameters across
        fn's definitions, or None when that cannot be bounded -- an
        invocation in a loop, a function-pointer parameter used other than by
        calling it, or no recognisable function-pointer parameter at all."""
        if fn not in self.defs:
            return None
        best = 0
        for _path, body, params in self.defs[fn]:
            fnp = _fnptr_params(params)
            if not fnp:
                return None
            # A macro may repeat the call (TWICE(body(ctx))) or wrap it in a
            # loop: expand those first (codex r3).
            body, why = self._expand(body, frozenset(fnp))
            if why:
                return None
            loops = _loop_spans(body)
            n = 0
            for name in fnp:
                uses = len(re.findall(r"\b%s\b" % name, body))
                calls = list(re.finditer(r"(?<![\w.>])%s\s*\(" % name, body))
                if uses != len(calls):
                    return None
                if any(s <= c.start() < e for c in calls for s, e in loops):
                    return None
                n += len(calls)
            best = max(best, n)
        return best

    def runner_slot(self, g, k):
        """True when argument k of g is a function-pointer parameter in every
        definition of g, and g only ever calls it (fnptr_mult)."""
        if g not in self.defs:
            return False
        for _p, _b, params in self.defs[g]:
            names = _param_names(params)
            if k >= len(names) or names[k] not in _fnptr_params(params):
                return False
        return self.fnptr_mult(g) is not None

    # -- the bound -------------------------------------------------------------
    def bound(self, fn, stack=()):
        """(bound or None, why, reads_raw). No value is provisional -- a
        cycle is None outright -- so every result is memoised."""
        if fn in self.memo:
            return self.memo[fn]
        if fn in stack:
            return (None, "recursion through %s" % fn, False)
        self.memo[fn] = result = self._bound(fn, stack + (fn,))
        return result

    def _bound(self, fn, stack):
        if fn not in self.defs:
            return (None, "unresolved %s" % fn, False)
        if fn not in self.readers:
            return (0, "", False)
        best, raw = 0, False
        for i, (_path, body, params) in enumerate(self.defs[fn]):
            if (fn, i) in self.bad:
                return (None, "%s: %s" % (fn, self.bad[(fn, i)]), raw)
            raw = raw or bool(RAW_ACCESS.search(body))
            total, why, r = self._body(fn, i, body, params, stack)
            raw = raw or r
            if total is None:
                return (None, why, raw)
            best = max(best, total)
        return (best, "", raw)

    def _body(self, fn, i, body, params, stack):
        own = self.ctx[(fn, i)]
        fnp = _fnptr_params(params)
        loops = _loop_spans(body)
        match, inner = _paren_tree(body)
        total, raw = 0, False
        for m in _IDENT.finditer(body):
            t, p = m.group(0), m.start()
            called = _is_called(body, m.end())
            if _is_member(body, p):
                if t == "callback" and called:
                    return (None, "%s calls through a callback member" % fn,
                            raw)
                continue
            o = inner[p]
            in_call = o >= 0 and o in match
            if t in own and not called and in_call:
                kind, name = _callee(body, o)
                _k, a = _arg_at(body, o, match[o], p)
                if kind == "name" and _unparen(a) == t and \
                        name not in self.defs and name not in fnp and \
                        name not in self.macros:
                    return (None, "%s gives its scpi_t* to %s, which is not "
                            "defined" % (fn, name), raw)
            if t != PRIMITIVE and t not in self.readers:
                continue
            in_loop = any(s <= p < e for s, e in loops)
            if called:
                op = body.index("(", m.end())
                cl = match.get(op, -1)
                if cl < 0:
                    return (None, "%s: a call to %s is not closed" % (fn, t),
                            raw)
                argv = _split_args(body[op + 1:cl])
                for k in sorted(self.ctx_positions(t)):
                    if k < len(argv) and _unparen(argv[k]) not in own:
                        return (None, "%s gives %s's scpi_t* parameter %r, "
                                "which is not its own context" % (
                                    fn, t, argv[k]), raw)
                if t == PRIMITIVE:
                    sub = 1
                else:
                    sub, why, r = self.bound(t, stack)
                    raw = raw or r
                    if sub is None:
                        return (None, why, raw)
                if sub and in_loop:
                    return (None, "%s reads through %s in a loop" % (fn, t),
                            raw)
                total += sub
                continue
            if in_call:
                kind, name = _callee(body, o)
                k, a = _arg_at(body, o, match[o], p)
                if kind == "name" and a == t and t == PRIMITIVE:
                    return (None, "%s passes SCPI_Parameter itself to %s"
                            % (fn, name), raw)
                if kind == "name" and a == t and self.runner_slot(name, k):
                    sub, why, r = self.bound(t, stack)
                    raw = raw or r
                    if sub is None:
                        return (None, why, raw)
                    if sub and in_loop:
                        return (None, "%s passes %s in a loop" % (fn, t), raw)
                    total += sub * self.fnptr_mult(name)
                    continue
            if "%s %s" % (fn, t) in self.addr_ok:
                continue    # reviewed: t never runs inside a command callback
            return (None, "%s takes the address of %s" % (fn, t), raw)
        return (total, "", raw)

    # -- whole-table facts -------------------------------------------------------
    def global_problems(self, addr_ok):
        """The facts the model rests on, checked over every compiled file:
        each SCPI_Parameter call takes a context name, and each mention of
        a reader that is neither a call nor a runner argument is the command
        table's `.callback = X` or a reviewed entry `taker target` in
        scpi_param_bound-addr.txt. -> (problems, the addr entries used)."""
        problems, used = [], set()
        for fn, entries in self.defs.items():
            for i, (path, body, _params) in enumerate(entries):
                own = self.ctx[(fn, i)]
                match, inner = _paren_tree(body)
                for m in re.finditer(r"\b%s\s*\(" % PRIMITIVE, body):
                    if fn == PRIMITIVE or _is_member(body, m.start()):
                        continue
                    close = _close_paren(body, m.end() - 1)
                    first = _split_args(body[m.end():close])[0]
                    if _unparen(first) not in own:
                        problems.append(
                            "%s: %s() calls SCPI_Parameter(%s, ...), whose "
                            "first argument is not its scpi_t* context; the "
                            "bound cannot follow that read"
                            % (path, fn, first or "?"))
                for m in _IDENT.finditer(body):
                    t = m.group(0)
                    if t not in self.macros and t not in self.readers and \
                            t != PRIMITIVE:
                        continue
                    if _is_member(body, m.start()):
                        continue
                    if t in self.macros:
                        if not self._macro_addr(body, m):
                            continue
                    elif (t not in self.readers and t != PRIMITIVE) or \
                            _is_called(body, m.end()) or \
                            (t == PRIMITIVE and fn == PRIMITIVE):
                        continue
                    o = inner[m.start()]
                    if o >= 0 and o in match:
                        kind, name = _callee(body, o)
                        k, a = _arg_at(body, o, match[o], m.start())
                        if kind == "name" and a == t and \
                                t != PRIMITIVE and \
                                self.runner_slot(name, k):
                            continue
                    key = "%s %s" % (fn, t)
                    if key in addr_ok:
                        used.add(key)
                        continue
                    problems.append(
                        "%s: %s takes the address of the reader %s -- a call "
                        "through it could read parameters the bound does not "
                        "count. Review it and list `%s` in "
                        "scpi_param_bound-addr.txt with a reason"
                        % (path, fn, t, key))
        for fn, entries in self.defs.items():
            for i, (path, body, params) in enumerate(entries):
                # A call through a `callback` member that is handed this
                # function's context is a dispatch the bound cannot see,
                # whatever table the member came from (codex r5).
                own = self.ctx[(fn, i)]
                for m in re.finditer(r"(?:->|\.)\s*callback\s*\(", body):
                    close = _close_paren(body, m.end() - 1)
                    if fn != DISPATCHER and own & set(
                            _IDENT.findall(body[m.end():close])):
                        problems.append(
                            "%s: %s calls a `callback` member with its "
                            "scpi_t* context -- a dispatch the bound cannot "
                            "follow" % (path, fn))
                # The signature counts: `const scpi_command_t *cmd` (r5).
                if not TABLE_TOKENS & set(_IDENT.findall(
                        body + " " + (params or ""))):
                    continue
                for m in re.finditer(r"(?:->|\.)\s*callback\b", body):
                    after = body[m.end():m.end() + 20].lstrip()
                    before = body[:m.start()].rstrip()
                    if after.startswith(("==", "!=")) or \
                            before.endswith(("==", "!=")):
                        continue
                    if fn == DISPATCHER and after.startswith("("):
                        continue
                    problems.append(
                        "%s: %s uses a command's `callback` other than by "
                        "comparing it; a call through a copy could read "
                        "parameters the bound does not count" % (path, fn))
        for path, why, toks in self.skipped:
            for t in list(toks):
                if t in self.macros:
                    toks = toks | self._macro_tokens(t, set())
            hit = sorted((toks & (self.readers | TABLE_TOKENS |
                                  {PRIMITIVE, "scpi_t"})) |
                         set(t for t in toks if RAW_ACCESS.match(t)))
            if hit:
                problems.append(
                    "%s is not read as C (%s) yet names %s; a function in it "
                    "could read parameters the bound never sees"
                    % (path, why, ", ".join(hit[:5])))
        for path, code in self.file_scope.items():
            # `.callback = X` is exempt only inside libscpi's command table
            # itself; another table's entry is a stored reader (codex r5).
            t0 = code.find(TABLE_OPEN)
            t1 = (cdef.match_brace(code, t0 + len(TABLE_OPEN) - 1) or -1) \
                if t0 >= 0 else -1
            for m in _IDENT.finditer(code):
                t = m.group(0)
                if t not in self.macros and t not in self.readers and \
                        t != PRIMITIVE:
                    continue
                if _is_member(code, m.start()) or (
                        t0 <= m.start() < t1 and re.search(
                            r"\.callback\s*=\s*$", code[:m.start()])):
                    continue
                if t in self.macros:
                    if not self._macro_addr(code, m):
                        continue
                elif (t not in self.readers and t != PRIMITIVE) or \
                        _is_called(code, m.end()):
                    continue
                problems.append("%s: the reader %s is named at file scope "
                                "other than as a command's .callback"
                                % (path, t))
        return problems, used


# ---------------------------------------------------------------------------
# the census: lexical, fail-closed, run BEFORE the analysis
# ---------------------------------------------------------------------------
# Every finding after the fail-closed rewrite (codex r3-r5) was preprocessor or
# table obfuscation the model then had to learn. The census refuses those
# shapes outright, so the model never has to reason about them. It reads only
# the SCPI translation units -- files defining a reader or naming scpi_t -- and
# the headers they include, resolving a macro only against definitions that
# translation unit can see (the tree's macro namespace is not one namespace:
# wolfSSL's `S` is not SCPI's).
#
#   1. #define whose name or body is a C STATEMENT keyword. Type and storage
#      aliases (portCHAR char, WC_INLINE inline) are vendor-wide and cannot
#      repeat or hide code; a statement keyword can (#define WHILE while).
#   1b.#define named after the parameter API (SCPI_Param*, SCPI_Parameter)
#      outside libscpi itself, or an object-like alias of one
#      (#define READ_INT SCPI_ParamInt32).
#   2. `##` with an identifier operand in a macro SCPI code invokes, directly
#      or through other macros (GNU `, ##__VA_ARGS__` is not a paste).
#   3. a scpi_command_t table other than scpi_commands[].
#   4. a context handed to anything but a defined function, a macro or a
#      validated runner's function pointer -- except the REVIEWED hand-offs
#      below.
STATEMENT_KEYWORDS = frozenset((
    "for", "while", "do", "goto", "if", "else", "switch", "case", "default",
    "return", "break", "continue"))
LIBSCPI_DIR = "libraries/scpi/libscpi/"
# Reviewed context hand-offs (category 4). libscpi's transport interface
# (scpi_interface_t: write, flush, error, control, reset) points at transport
# functions assigned in an initializer, so a reader there would already be a
# reader named at file scope (global_problems). memset/memcpy/memmove are
# libscpi initialising or shifting its own input buffer.
CTX_INTERFACE_CALLS = frozenset(("write", "flush", "error", "control", "reset"))
CTX_LIBC_CALLS = frozenset(("memset", "memcpy", "memmove"))
# _DEFINE and _INCLUDE run on text after translation phase 2 (census's
# `joined`), so a directive is one line however it was split (#1459).
_DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+)(\(([^)]*)\))?"
                     r"([^\n]*)", re.M)
_PASTE_IDENT = re.compile(r"(?:\b(?!__VA_ARGS__\b)[A-Za-z_]\w*\s*##|"
                          r"##\s*(?!__VA_ARGS__\b)[A-Za-z_])")
_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*[<"]([^>"]+)[>"]', re.M)
# `%:` is a digraph for `#` (and `%:%:` for `##`), `??=` a trigraph for it.
# Every collector here reads `#` only, so a `%:define` or `%:include` would
# be invisible to the bound: refused outright, never parsed (#1442 r8).
#
# The two are searched in DIFFERENT texts because C replaces them in
# different translation phases (C11 5.1.1.2; #1459). Trigraphs go in phase 1,
# BEFORE backslash-newlines are spliced in phase 2, so they are searched in
# the raw text: `??` + splice + `=` is never a trigraph and must not be
# refused. Digraphs are phase-3 tokens, AFTER the splice, so they are searched
# in the joined text: `%` + splice + `:` IS `%:`. `??/` is a trigraph for a
# backslash, so `??/` + newline is a splice the joined text does not make:
# refused too. (XC32 builds in a GNU mode that ignores trigraphs; refusing
# them regardless is the fail-closed direction.)
_DIGRAPH_HASH = re.compile(r"%:")
_TRIGRAPH = re.compile(r"\?\?[=/]")


def _headers():
    out = {}
    for d, _dirs, files in os.walk(os.path.join(REPO, "firmware", "src")):
        for f in files:
            if f.endswith(".h"):
                out.setdefault(f, []).append(
                    os.path.relpath(os.path.join(d, f), REPO).replace(os.sep, "/"))
    return out


def census(sources, graph, headers=None, stats=None):
    """The lexical census (above). -> problems. `stats`, a dict, is filled
    with what was scanned, so a clean run shows its coverage."""
    stats = {} if stats is None else stats
    headers = _headers() if headers is None else headers

    def text(p):
        if p in sources:
            return sources[p]
        try:
            with open(os.path.join(REPO, p), encoding="utf-8",
                      errors="replace") as fh:
                return fh.read()
        except OSError:
            return ""

    joins = {}

    def joined(p):
        """`text(p)` after phase 2, the text every directive reader below
        uses: a split `#\\<nl>define`, `READ_\\<nl>INT`, `#\\<nl>#` or
        `#\\<nl>include` read raw was a directive, a name or a paste the
        census never saw (#1459). A splice is DELETED, as the compiler does,
        not replaced by a space: `a#\\<nl>#b` pastes."""
        if p not in joins:
            joins[p] = cdef.splice(text(p))[0]
        return joins[p]

    def defines(p):
        return [(m.group(1), m.group(3) if m.group(2) else None,
                 m.group(4).strip())
                for m in _DEFINE.finditer(joined(p))]

    closures = {}

    def closure(p):
        if p not in closures:
            out, todo = set(), [p]
            while todo:
                q = todo.pop()
                if q in out:
                    continue
                out.add(q)
                for inc in _INCLUDE.findall(joined(q)):
                    todo.extend(headers.get(os.path.basename(inc), ()))
            closures[p] = out
        return closures[p]

    api = graph.readers | {PRIMITIVE}
    seeds = {}
    for fn, entries in graph.defs.items():
        for path, body, params in entries:
            if fn in graph.readers or "scpi_t" in body + " " + (params or ""):
                seeds.setdefault(path, []).append(body)
    problems, seen_def = [], set()
    invoked, reviewed_handoffs = set(), 0
    alt_seen = set()
    for path in sorted(seeds):
        visible = {}
        for q in sorted(closure(path)):
            if q not in alt_seen:
                alt_seen.add(q)
                if _TRIGRAPH.search(cdef.mask(text(q))) or \
                        _DIGRAPH_HASH.search(cdef.mask(joined(q),
                                                       already_spliced=True)):
                    problems.append(
                        "census: %s: a %%: digraph or ??= / ??/ trigraph -- a "
                        "directive, paste or splice spelled that way is "
                        "invisible to the bound" % q)
            for name, mparams, body in defines(q):
                visible.setdefault(name, []).append((q, mparams, body))
                if (q, name, body) in seen_def:
                    continue
                seen_def.add((q, name, body))
                if name in STATEMENT_KEYWORDS or body in STATEMENT_KEYWORDS:
                    problems.append(
                        "census: %s: #define %s %s -- a statement keyword "
                        "renamed can hide a loop or a jump from the bound"
                        % (q, name, body))
                if (name == PRIMITIVE or name.startswith("SCPI_Param")) and \
                        LIBSCPI_DIR not in q:
                    problems.append(
                        "census: %s: #define %s -- names the parameter API "
                        "outside libscpi" % (q, name))
                if mparams is None and re.fullmatch(
                        r"\(?\s*([A-Za-z_]\w*)\s*\)?", body) and \
                        re.fullmatch(r"\(?\s*([A-Za-z_]\w*)\s*\)?",
                                     body).group(1) in api:
                    problems.append(
                        "census: %s: #define %s %s -- an alias of a reader "
                        "hides its address and its calls" % (q, name, body))
        # 2. pasting in any macro this translation unit's SCPI code invokes.
        todo = set()
        for body in seeds[path]:
            todo |= set(_IDENT.findall(body)) & set(visible)
        done = set()
        while todo:
            name = todo.pop()
            if name in done:
                continue
            done.add(name)
            invoked.add(name)
            for q, _mp, body in visible[name]:
                # #1442 r7: the graph follows a macro by its identifiers, so a
                # call through a MEMBER -- `ctx->cmdlist[i].callback(ctx)`, any
                # `->fn(` / `.fn(` -- is a dispatch it cannot see. Refused in
                # every macro SCPI code invokes (none on the tree as written).
                if MACRO_INDIRECT_CALL.search(body):
                    problems.append(
                        "census: %s: #define %s calls through a member or the "
                        "command table and is invoked by SCPI code in %s -- a "
                        "dispatch the bound cannot follow" % (q, name, path))
                if _PASTE_IDENT.search(body):
                    problems.append(
                        "census: %s: #define %s uses ## and is invoked by SCPI "
                        "code in %s -- a pasted name the bound cannot read"
                        % (q, name, path))
                todo |= set(_IDENT.findall(body)) & set(visible)
    # 3. one command table.
    for path, code in graph.file_scope.items():
        for m in re.finditer(r"\bscpi_command_t\b[^;{}()]*?\b([A-Za-z_]\w*)"
                             r"\s*(\[|=)", code):
            if m.group(1) != "scpi_commands":
                problems.append(
                    "census: %s: scpi_command_t table %s -- a second table's "
                    "callbacks are dispatched where the bound cannot see"
                    % (path, m.group(1)))
    # 4. where a context goes.
    for fn, entries in graph.defs.items():
        for i, (path, body, params) in enumerate(entries):
            own = graph.ctx[(fn, i)]
            if not own:
                continue
            fnp = set(_fnptr_params(params))
            match, inner = _paren_tree(body)
            for m in _IDENT.finditer(body):
                if m.group(0) not in own or _is_member(body, m.start()):
                    continue
                # `context->x` and `&context->x` hand over a member, not the
                # context: only a reader can read parameters, and a reader
                # takes the context itself.
                if re.match(r"\s*(?:->|\.)", body[m.end():]):
                    continue
                o = inner[m.start()]
                if o < 0 or o not in match:
                    continue
                kind, name = _callee(body, o)
                if kind is None:
                    continue
                if kind == "name" and (name in graph.defs or
                                       name in graph.macros or name in fnp):
                    continue
                if kind == "name" and name in CTX_LIBC_CALLS:
                    reviewed_handoffs += 1
                    continue
                if kind == "member" and name in CTX_INTERFACE_CALLS and \
                        re.search(r"\b%s\s*->\s*interface\s*->\s*%s\s*$"
                                  % (re.escape(m.group(0)), name),
                                  body[:o].rstrip()):
                    reviewed_handoffs += 1
                    continue
                if kind == "member" and name == "callback" and \
                        fn == DISPATCHER:
                    reviewed_handoffs += 1
                    continue
                problems.append(
                    "census: %s: %s hands its context to %s, which is not a "
                    "function the bound can follow"
                    % (path, fn, name or "an expression call"))
    stats.update(units=len(seeds),
                 closure=len(set().union(*closures.values()) if closures
                             else set()),
                 defines=len(seen_def), invoked=len(invoked),
                 handoffs=reviewed_handoffs)
    return problems


# ---------------------------------------------------------------------------
# the table
# ---------------------------------------------------------------------------
def table_rows(scpi_text):
    """[(match, pattern, callback, declared, gate names, region offset)] for
    every live row. `declared` is n, None (no SCPI_MAXP) or -1 (several)."""
    start = scpi_text.find(TABLE_OPEN)
    if start < 0:
        raise Refused("scpi_commands[] not found")
    end = cdef.match_brace(cdef.mask(scpi_text), start + len(TABLE_OPEN) - 1)
    if end is None:
        raise Refused("scpi_commands[] is not closed")
    region = scpi_text[start:end]
    masked = cdef.mask(region)
    # Live rows, less libscpi's {NULL, ...} terminator.
    live = len(re.findall(r"\.pattern\s*=(?!\s*NULL\b)", masked))
    rows = []
    for m in ROW.finditer(region):
        if not masked[m.start("lead"):m.end("cb")].strip().startswith("{"):
            continue        # inside a comment: masked to blanks
        tag = m.group("tag") or ""
        maxp = MAXP_TOKEN.findall(tag)
        if any(OCTAL_LITERAL.match(t) for t in maxp):
            raise Refused("%s: SCPI_MAXP(%s) -- a leading-zero literal is octal "
                          "in C; write the maximum in decimal"
                          % (m.group("pat"), maxp[0]))
        declared = None if not maxp else (int(maxp[0]) if len(maxp) == 1 else -1)
        leftover = MAXP_TOKEN.sub("", GATE_TOKEN.sub("", tag)).replace("|", "")
        if leftover.strip():
            raise Refused("%s: .tag %r is not SCPI_TAG_* and SCPI_MAXP(n) "
                          "joined by |" % (m.group("pat"), tag))
        rows.append((m, m.group("pat"), m.group("cb"), declared,
                     GATE_TOKEN.findall(tag), start))
    if len(rows) != live:
        raise Refused("the table has %d live rows but %d are in the canonical "
                      "one-line shape; refusing to judge a partial table"
                      % (live, len(rows)))
    return rows


def read_list(path):
    """{entry: reason} from a list file; every entry needs a reason comment
    directly above it."""
    out = {}
    if not os.path.exists(path):
        return out
    reason = None
    with open(path, encoding="utf-8") as fh:
        for line in fh:
            s = line.strip()
            if not s:
                reason = None
            elif s.startswith("#"):
                reason = s
            else:
                if reason is None:
                    raise Refused("%s: entry %r has no reason comment directly "
                                  "above it" % (os.path.basename(path), s))
                out[s] = reason
                reason = None
    return out


def reviewed(unchecked):
    """{pattern: reviewed maximum or None} from the unchecked list, whose
    entries are `PATTERN` (no maximum) or `PATTERN = n` (a maximum a person
    reviewed, its reason in the comment above)."""
    out = {}
    for entry in unchecked:
        m = re.match(r"^(\S+)\s*=\s*(\d+)$", entry)
        if m:
            out[m.group(1)] = int(m.group(2))
        elif re.match(r"^\S+$", entry):
            out[entry] = None
        else:
            raise Refused("scpi_param_bound-unchecked.txt: %r is neither "
                          "PATTERN nor PATTERN = n" % entry)
    return out


def check(sources, scpi_text, unchecked, raw_ok, limit, addr_ok=None,
          headers=None, stats=None):
    addr_ok = addr_ok or {}
    graph = Graph(sources, addr_ok)
    problems = census(sources, graph, headers, stats) + list(graph.problems)
    gp, used = graph.global_problems(addr_ok)
    problems += gp
    for k in sorted(set(addr_ok) - used):
        problems.append("scpi_param_bound-addr.txt lists %s, which no longer "
                        "takes that reader's address" % k)
    review = reviewed(unchecked)
    seen_unchecked, seen_raw = set(), set()
    for _m, pat, cb, declared, _gate, _off in table_rows(scpi_text):
        b, why, raw = graph.bound(cb)
        if raw:
            seen_raw.add(cb)
            if cb not in raw_ok:
                problems.append(
                    "%s (%s): its call graph reads libscpi's raw program data, "
                    "so it may read parameters the bound cannot count -- review "
                    "it and list %s in scpi_param_bound-raw.txt with a reason"
                    % (pat, cb, cb))
        if declared == -1:
            problems.append("%s: more than one SCPI_MAXP in its .tag" % pat)
            continue
        if cb == PLACEHOLDER:
            if declared is not None:
                problems.append(
                    "%s: a %s placeholder declares SCPI_MAXP(%d); it must "
                    "declare none, so it keeps its -200 'registered but not "
                    "implemented' answer (#806) (run --write)"
                    % (pat, PLACEHOLDER, declared))
            continue
        if b is None:
            seen_unchecked.add(pat)
            if pat not in review:
                problems.append(
                    "%s (%s): unanalysable (%s) -- list it in "
                    "scpi_param_bound-unchecked.txt with a reason, as PATTERN "
                    "(no SCPI_MAXP) or PATTERN = n (a reviewed maximum)"
                    % (pat, cb, why))
            elif review[pat] is not None and review[pat] > limit:
                problems.append("%s: reviewed maximum %d exceeds "
                                "SCPI_MAXP_LIMIT %d" % (pat, review[pat], limit))
            elif declared != review[pat]:
                problems.append(
                    "%s: unanalysable (%s); scpi_param_bound-unchecked.txt "
                    "gives it %s, but the row declares %s (run --write)" % (
                        pat, why, "no maximum" if review[pat] is None else
                        "SCPI_MAXP(%d)" % review[pat], "none" if declared
                        is None else "SCPI_MAXP(%d)" % declared))
            continue
        if b > limit:
            problems.append("%s: bound %d exceeds SCPI_MAXP_LIMIT %d"
                            % (pat, b, limit))
            continue
        if declared is None:
            problems.append("%s (%s): declares no SCPI_MAXP; its bound is %d "
                            "(run --write)" % (pat, cb, b))
        elif declared != b:
            problems.append(
                "%s (%s): declares SCPI_MAXP(%d) but its callback can read %d "
                "-- %s (run --write)" % (
                    pat, cb, declared, b,
                    "a VALID command would be refused" if declared < b
                    else "too lenient"))
    for k in sorted(set(review) - seen_unchecked):
        problems.append("scpi_param_bound-unchecked.txt lists %s, which is "
                        "bounded or no longer a row" % k)
    for k in sorted(set(raw_ok) - seen_raw):
        problems.append("scpi_param_bound-raw.txt lists %s, whose call graph "
                        "no longer reads raw program data" % k)
    return problems


def write(sources, scpi_text, unchecked=None, addr_ok=None, limit=None):
    """`scpi_text` with every row's SCPI_MAXP set to its bound -- for an
    unanalysable row, to its reviewed maximum or none -- gate tags kept in
    their order. Refuses a maximum above `limit`: .tag's four bits cannot
    hold it, and the value it would decode to is wrong (codex r3)."""
    graph = Graph(sources, addr_ok or {})
    gp, _used = graph.global_problems(addr_ok or {})
    if graph.problems or gp:
        raise Refused("; ".join(graph.problems + gp))
    review = reviewed(unchecked or {})
    out, last = [], 0
    for m, pat, cb, _declared, gate, off in table_rows(scpi_text):
        b, _why, _raw = graph.bound(cb)
        if b is None:
            b = review.get(pat)
        if cb == PLACEHOLDER:
            b = None
        if b is not None and limit is not None and b > limit:
            raise Refused("%s: maximum %d exceeds SCPI_MAXP_LIMIT %d"
                          % (pat, b, limit))
        parts = list(gate) + ([] if b is None else ["SCPI_MAXP(%d)" % b])
        line = m.group("lead") + (", .tag = %s" % " | ".join(parts)
                                  if parts else "") + ",}," + m.group("trail")
        out.append(scpi_text[last:off + m.start()])
        out.append(line)
        last = off + m.end()
    out.append(scpi_text[last:])
    return "".join(out)


# ---------------------------------------------------------------------------
# self-test
# ---------------------------------------------------------------------------
_FIX_LIB = """
scpi_bool_t SCPI_Parameter(scpi_t * context, scpi_parameter_t * p, scpi_bool_t m) {
    return lex(&context->param_list);
}
scpi_bool_t SCPI_ParamInt32(scpi_t * context, int32_t * v, scpi_bool_t m) {
    scpi_parameter_t p;
    return SCPI_Parameter(context, &p, m);
}
"""
_FIX_CBS = """
static scpi_result_t Helper(scpi_t * ctx) {
    int32_t v;
    return SCPI_ParamInt32(ctx, &v, TRUE);
}
scpi_result_t One(scpi_t * context) { int32_t a; SCPI_ParamInt32(context, &a, TRUE); return 0; }
scpi_result_t Two(scpi_t * context) { int32_t a; SCPI_ParamInt32(context, &a, TRUE); return Helper(context); }
scpi_result_t Zero(scpi_t * context) { context->interface->write(context, "x", 1); return 0; }
scpi_result_t Loop(scpi_t * context) { int32_t a; for (int i = 0; i < 3; i++) { SCPI_ParamInt32(context, &a, FALSE); } return 0; }
static scpi_result_t Runner(scpi_t * context, scpi_result_t (*body)(scpi_t *)) { return body(context); }
static scpi_result_t Body2(scpi_t * context) { int32_t a, b; SCPI_ParamInt32(context, &a, TRUE); SCPI_ParamInt32(context, &b, TRUE); return 0; }
scpi_result_t Run(scpi_t * context) { return Runner(context, Body2); }
scpi_result_t Raw(scpi_t * context) { return context->parser_state.programData.len > 0; }
static void SCPI_ErrorPush(scpi_t * context, int16_t err) { (void)err; }
static scpi_result_t SCPI_NotImplemented(scpi_t * context) { SCPI_ErrorPush(context, -200); return 1; }
scpi_result_t Rec(scpi_t * context) { int32_t a; SCPI_ParamInt32(context, &a, TRUE); return Rec(context); }
static void Opaque(const void *owner) { scpi_t *c = (scpi_t *)owner; int32_t a; SCPI_ParamInt32(c, &a, TRUE); }
scpi_result_t ViaVoid(scpi_t * context) { Opaque(context); return 0; }
#define RESULT_OF(ctx, v) EmitIt((ctx), (v), 10)
static scpi_bool_t EmitIt(scpi_t * context, int v, int base) { return TRUE; }
scpi_result_t ViaMacro(scpi_t * context) { RESULT_OF(context, 3); return 0; }
#define RESULT_STR(ctx, d) EmitIt((ctx), strlen(d), 10)
scpi_result_t ViaLibc(scpi_t * context) { RESULT_STR(context, "x"); return 0; }
#define READ_VIA(ctx) Helper(ctx)
scpi_result_t ViaMacroRead(scpi_t * context) { return READ_VIA(context); }
static scpi_result_t Body1(scpi_t * context) { int32_t a; SCPI_ParamInt32(context, &a, TRUE); return 0; }
static scpi_result_t Twice(scpi_t * context, scpi_result_t (*body)(scpi_t *)) { body(context); return body(context); }
scpi_result_t RunTwice(scpi_t * context) { return Twice(context, Body1); }
scpi_result_t Alias(scpi_t * context) { void *p = context; int32_t v; return SCPI_ParamInt32(p, &v, TRUE); }
static void ReadVoid(void *q) { scpi_t *c = (scpi_t *)q; int32_t v; SCPI_ParamInt32(c, &v, TRUE); }
scpi_result_t AliasCallee(scpi_t * context) { void *alias1401 = context; ReadVoid(alias1401); return 0; }
static void Outer(void *p2) { ReadVoid(p2); }
scpi_result_t PassThrough(scpi_t * context) { Outer(context); return 0; }
static void ReadGlobal(void) { int32_t v; SCPI_ParamInt32(gStash, &v, TRUE); }
scpi_result_t ViaGlobal(scpi_t * context) { gStash = context; ReadGlobal(); return 0; }
static void ReadMember(void) { int32_t v; SCPI_ParamInt32(gBox.held, &v, TRUE); }
scpi_result_t ViaMember(scpi_t * context) { gBox.held = context; ReadMember(); return 0; }
scpi_result_t ViaDeref(scpi_t * context) { *gSlot = context; return Later(); }
scpi_result_t ViaInit(scpi_t * context) { struct box b = { context }; return Later2(&b); }
static scpi_t * Same(scpi_t * c) { return c; }
scpi_result_t ViaReturn(scpi_t * context) { void *r = Same(context); int32_t v; return SCPI_ParamInt32(r, &v, TRUE); }
scpi_result_t DoBare(scpi_t * context) { int32_t v; int i = 0; do SCPI_ParamInt32(context, &v, TRUE); while (++i < 2); return 0; }
scpi_result_t ForNested(scpi_t * context) { int32_t v; for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) SCPI_ParamInt32(context, &v, TRUE); return 0; }
scpi_result_t GotoBack(scpi_t * context) { int32_t v; int i = 0; again: SCPI_ParamInt32(context, &v, TRUE); if (++i < 2) goto again; return 0; }
scpi_result_t GotoFwd(scpi_t * context) { int32_t v; if (!SCPI_ParamInt32(context, &v, TRUE)) goto out; return 0; out: return 1; }
scpi_result_t GotoPtr(scpi_t * context) { int32_t v; int n = 0; void *next = &&again; again: SCPI_ParamInt32(context, &v, TRUE); if (++n < 2) goto *next; return 0; }
scpi_result_t CycA(scpi_t * context) { return CycB(context); }
scpi_result_t CycB(scpi_t * context) { int32_t v; SCPI_ParamInt32(context, &v, TRUE); return CycA(context); }
static void QuietA(scpi_t * context) { QuietB(context); }
static void QuietB(scpi_t * context) { if (gFlag) { QuietA(context); } }
scpi_result_t QuietRow(scpi_t * context) { int32_t v; SCPI_ParamInt32(context, &v, TRUE); QuietA(context); return 0; }
scpi_result_t ParenAlias(scpi_t * context) { void *alias = (context); int32_t v; return SCPI_ParamInt32(alias, &v, TRUE); }
scpi_result_t MemoA(scpi_t * context) { MemoB(context); return MemoB(context); }
scpi_result_t MemoB(scpi_t * context) { int32_t v = 0; if (!SCPI_ParamInt32(context, &v, FALSE) || v == 0) return 0; return MemoA(context); }
#define TWICE(expr) ((expr), (expr))
#define READ_ARGS(args...) args
scpi_result_t NamedVa(scpi_t * context) { int32_t v; READ_ARGS(SCPI_ParamInt32(context, &v, TRUE)); return 0; }
scpi_result_t ViaTwice(scpi_t * context) { int32_t v; return TWICE(SCPI_ParamInt32(context, &v, TRUE)); }
#define TWICE_STMT(stmt) do { stmt; stmt; } while (0)
scpi_result_t ViaTwiceStmt(scpi_t * context) { int32_t v; TWICE_STMT(SCPI_ParamInt32(context, &v, TRUE)); return 0; }
#define ONCE_STMT(stmt) do { stmt; } while (0)
scpi_result_t ViaOnceStmt(scpi_t * context) { int32_t v; ONCE_STMT(SCPI_ParamInt32(context, &v, TRUE)); return 0; }
#define LOOP_STMT(stmt) while (gFlag) { stmt; }
scpi_result_t ViaLoopStmt(scpi_t * context) { int32_t v; LOOP_STMT(SCPI_ParamInt32(context, &v, TRUE)); return 0; }
#define READ_ONE SCPI_ParamInt32(context, &v, TRUE)
scpi_result_t ViaObject(scpi_t * context) { int32_t v; return READ_ONE; }
static scpi_t *gSaved1401;
static void ReadSaved(void) { int32_t v; SCPI_ParamInt32(gSaved1401, &v, TRUE); }
static void RunBody(void (*body)(void)) { body(); body(); }
scpi_result_t StoredRunner(scpi_t * context) { gSaved1401 = context; RunBody(ReadSaved); return 0; }
scpi_result_t Ternary(scpi_t * context) { int32_t v; return SCPI_ParamInt32(gFlag ? context : context, &v, TRUE); }
scpi_result_t Cast(scpi_t * context) { int32_t v; return SCPI_ParamInt32((scpi_t *)context, &v, TRUE); }
scpi_result_t Stores(scpi_t * context) { (void)context; gSaved1401 = context; if (context == NULL) return 1; return One(context); }
scpi_result_t Reenter(scpi_t * context) { return processCommand(context); }
static scpi_bool_t processCommand(scpi_t * context) { const scpi_command_t * cmd = context->param_list.cmd; if (cmd->callback != NULL) { cmd->callback(context); } return TRUE; }
scpi_result_t DoCond(scpi_t * context) { int32_t v; int n = 0; do { ++n; } while (SCPI_ParamInt32(context, &v, TRUE) && n < 3); return 0; }
#define REPEAT(n) for (int i = 0; i < (n); ++i)
scpi_result_t ViaRepeat(scpi_t * context) { int32_t v; REPEAT(2) { SCPI_ParamInt32(context, &v, TRUE); } return 0; }
#define TWICE_CALL(e) ((e), (e))
static scpi_result_t RunTwiceMac(scpi_t * context, scpi_result_t (*body)(scpi_t *)) { TWICE_CALL(body(context)); return 0; }
scpi_result_t ViaRunTwiceMac(scpi_t * context) { return RunTwiceMac(context, Body1); }
#if NQ3
scpi_result_t Variant(scpi_t * context) { int32_t a; SCPI_ParamInt32(context, &a, TRUE); return 0; }
#else
scpi_result_t Variant(scpi_t * context) { int32_t a, b; SCPI_ParamInt32(context, &a, TRUE); SCPI_ParamInt32(context, &b, TRUE); return 0; }
#endif
"""
# Shapes the CENSUS refuses before any analysis (it would fail every table
# fixture that held them). The model still handles each exactly -- a second
# line behind the census -- so the bound tests below keep them.
_FIX_LEX = """
scpi_result_t Unres(scpi_t * context) { return SomethingElse(context); }
scpi_result_t Ptr(scpi_t * context) { return gTable[0](context); }
scpi_result_t Member(scpi_t * context) { return gOps->run(context); }
#define PASTE(a, b) a##b(context, &v, TRUE)
scpi_result_t ViaPaste(scpi_t * context) { int32_t v; return PASTE(SCPI_Param, Int32); }
#define READ_INT SCPI_ParamInt32
scpi_result_t ViaReadInt(scpi_t * context) { int32_t v; return READ_INT(context, &v, TRUE); }
scpi_result_t ViaPasteSecond(scpi_t * context) { int32_t v; PASTE(No, Op); return PASTE(SCPI_Param, Int32); }
#define PASTE2(a, b) PASTE(a, b)
scpi_result_t ViaPaste2(scpi_t * context) { int32_t v; return PASTE2(SCPI_Param, Int32); }
#define WHILE while
scpi_result_t ViaWhileMacro(scpi_t * context) { int32_t v; int i = 0; WHILE (i++ < 2) { SCPI_ParamInt32(context, &v, TRUE); } return 0; }
"""
# Each takes a reader's address other than as a countable runner argument,
# which is a problem for the whole table (global_problems) as well as making
# its own bound unbounded -- so it stays out of the table fixture.
_FIX_ADDR = """
static scpi_result_t Thrice(scpi_t * context, scpi_result_t (*body)(scpi_t *)) { for (int i = 0; i < 3; i++) { body(context); } return 0; }
scpi_result_t RunLoop(scpi_t * context) { return Thrice(context, Body1); }
static scpi_result_t Keep(scpi_t * context, scpi_result_t (*body)(scpi_t *)) { gSaved = body; return 0; }
scpi_result_t RunKept(scpi_t * context) { return Keep(context, Body1); }
scpi_result_t AmpRunner(scpi_t * context) { return Runner(context, &Body1); }
#define LOOP_CALL(e) while (gFlag) e
static scpi_result_t RunLoopMac(scpi_t * context, scpi_result_t (*body)(scpi_t *)) { LOOP_CALL(body(context)); return 0; }
scpi_result_t ViaRunLoopMac(scpi_t * context) { return RunLoopMac(context, Body1); }
"""
_FIX_ROWS = "\n".join((
    '    {.pattern = "A:ONE", .callback = One, .tag = SCPI_MAXP(1),},',
    '    {.pattern = "A:TWO", .callback = Two, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},',
    '    {.pattern = "A:ZERO?", .callback = Zero, .tag = SCPI_MAXP(0),},   /* #1 */',
    '    {.pattern = "A:LOOP", .callback = Loop,},',
    '    {.pattern = "A:RUN", .callback = Run, .tag = SCPI_MAXP(2),},  // why',
    '    {.pattern = "A:STUB", .callback = SCPI_NotImplemented,},',
    '//  {.pattern = "A:DEAD", .callback = One,},',
))


def _fixture(rows, extra=""):
    src = {"lib.c": _FIX_LIB, "cb.c": _FIX_CBS + extra}
    table = ("%s\n%s\n    {.pattern = NULL, .callback = NULL,},\n};\n"
             % (TABLE_OPEN, rows))
    return src, table


def _raises(fn):
    try:
        fn()
    except Refused:
        return True
    return False


def self_test():
    failures = []

    def ck(name, got, want):
        ok = got == want
        print("  %s  %s" % ("PASS" if ok else "FAIL", name))
        if not ok:
            failures.append(name)
            print("        got  %r\n        want %r" % (got, want))

    unchecked = {"A:LOOP": "# reads in a loop"}
    src, table = _fixture(_FIX_ROWS)
    g = Graph(dict(src, **{"addr.c": _FIX_ADDR, "lex.c": _FIX_LEX}))
    ck("bound: a direct read is 1", g.bound("One")[0], 1)
    ck("bound: a helper whose scpi_t* is named ctx is followed",
       g.bound("Two")[0], 2)
    ck("bound: a transport write reads nothing", g.bound("Zero")[0], 0)
    ck("bound: a read in a loop is unbounded", g.bound("Loop")[0], None)
    ck("bound: a runner's passed-in body is counted", g.bound("Run")[0], 2)
    ck("bound: a function in no compiled file reads nothing (a file that is "
       "not read as C must not name scpi_t: checked below)",
       g.bound("Unres")[0], 0)
    ck("bound: recursion is unbounded", g.bound("Rec")[0], None)
    ck("bound: two variants take the larger", g.bound("Variant")[0], 2)
    ck("bound: a result macro reads nothing", g.bound("ViaMacro")[0], 0)
    ck("bound: a libc call inside a macro reads nothing",
       g.bound("ViaLibc")[0], 0)
    ck("bound: a macro expanding to a reading helper is counted",
       g.bound("ViaMacroRead")[0], 1)
    ck("bound: raw program-data access is reported", g.bound("Raw")[2], True)
    ck("bound: a passed-in body run twice counts twice",
       g.bound("RunTwice")[0], 2)
    ck("bound: a passed-in body run in a loop is unbounded",
       g.bound("RunLoop")[0], None)
    ck("bound: a braceless do/while is a loop", g.bound("DoBare")[0], None)
    ck("bound: a braceless nested for is a loop",
       g.bound("ForNested")[0], None)
    ck("bound: a backward goto is a loop", g.bound("GotoBack")[0], None)
    ck("bound: a forward goto is not a loop", g.bound("GotoFwd")[0], 1)
    ck("bound: a NAMED variadic macro (`args...`) is unknown, not 0 "
       "(#1442 r8)", g.bound("NamedVa")[0], None)
    ck("bound: a computed goto may repeat anything (#1442 r7)",
       g.bound("GotoPtr")[0], None)
    ck("bound: a cycle that reads nothing does not make its caller "
       "unbounded", g.bound("QuietRow")[0], 1)
    ck("bound: a cycle through a reader is unbounded",
       g.bound("CycA")[0], None)
    ck("bound: ...and so is its other member, asked second",
       g.bound("CycB")[0], None)
    ck("bound: storing, comparing and (void)-casting the context, then "
       "reading through it bare, is counted", g.bound("Stores")[0], 1)
    # FAIL-CLOSED: each shape below is one the codex audits (r1, r2 #1442)
    # showed a modelling analyser certifying too LOW. Every one is now
    # unbounded (or exact), never a guess.
    for fn, why in (("ViaVoid", "a void* parameter cast back to scpi_t*"),
                    ("Alias", "a void* alias"),
                    ("ParenAlias", "a parenthesised alias"),
                    ("AliasCallee", "an alias handed to a helper"),
                    ("PassThrough", "a local cast inside a helper"),
                    ("ViaGlobal", "a copy stored in a global"),
                    ("ViaMember", "a copy stored in a member"),
                    ("ViaReturn", "a copy returned by a helper"),
                    ("StoredRunner", "a passed body reading a stored copy"),
                    ("Ternary", "a conditional expression"),
                    ("Cast", "a cast, even to scpi_t*"),
                    ("RunKept", "a passed body the runner only stores"),
                    ("AmpRunner", "a passed body given as &Body"),
                    ("ViaPaste", "a macro using ##"),
                    ("ViaLoopStmt", "a macro looping over its argument"),
                    ("DoCond", "a read in a do/while CONDITION (codex r4)"),
                    ("ViaPasteSecond", "a ## macro whose SECOND invocation "
                     "pastes a reader name (codex r4)"),
                    ("ViaPaste2", "a ## macro reached through a second "
                     "macro that passes its arguments on (codex r4)"),
                    ("ViaWhileMacro", "a macro that is a bare loop keyword "
                     "(codex r5)"),
                    ("ViaRepeat", "a macro that opens a loop around the "
                     "code after it, naming no reader (codex r3)"),
                    ("ViaRunLoopMac", "a runner calling its body through a "
                     "looping macro (codex r3)"),
                    ("Reenter", "a re-entrant dispatch")):
        ck("bound: unbounded -- %s" % why, g.bound(fn)[0], None)
    ck("bound: a macro evaluating its reading argument twice counts 2",
       g.bound("ViaTwice")[0], 2)
    ck("bound: ...also as do { s; s; } while (0)",
       g.bound("ViaTwiceStmt")[0], 2)
    ck("bound: do { s; } while (0) runs once", g.bound("ViaOnceStmt")[0], 1)
    ck("bound: a macro naming a reader, then called, is a call",
       g.bound("ViaReadInt")[0], 1)
    ck("bound: a runner calling its body through a macro that evaluates it "
       "twice counts 2 (codex r3)", g.bound("ViaRunTwiceMac")[0], 2)
    ck("bound: an object-like macro that reads is expanded and counted",
       g.bound("ViaObject")[0], 1)
    g2 = Graph(dict(src, **{"addr.c": _FIX_ADDR, "lex.c": _FIX_LEX}))
    ck("bound: recursion is unbounded whichever member is asked first",
       (g2.bound("MemoB")[0], g2.bound("MemoA")[0],
        g.bound("MemoA")[0], g.bound("MemoB")[0]), (None,) * 4)
    ck("check: a correct table is clean, and a commented row is not a row",
       check(src, table, unchecked, {}, 14, headers={}), [])

    def run(rows, unch=None, raw=None, extra="", limit=14, addr=None):
        s, t = _fixture(rows, extra)
        return check(s, t, unchecked if unch is None else unch, raw or {},
                     limit, addr or {}, headers={})

    def has(problems, text):
        return any(text in p for p in problems)

    ck("check: a maximum below the bound is refused",
       has(run(_FIX_ROWS.replace("Run, .tag = SCPI_MAXP(2)",
                                 "Run, .tag = SCPI_MAXP(1)")),
           "a VALID command would be refused"), True)
    ck("check: a leading-zero SCPI_MAXP (C octal) is refused, not read as "
       "decimal (#1442 r7)",
       _raises(lambda: run(_FIX_ROWS.replace("One, .tag = SCPI_MAXP(1)",
                                             "One, .tag = SCPI_MAXP(01)"))),
       True)
    ck("check: a leading-zero SCPI_MAXP_LIMIT is refused (#1442 r7)",
       _raises(lambda: maxp_limit("#define SCPI_MAXP_LIMIT 014\n")), True)
    ck("check: SCPI_MAXP(0) and SCPI_MAXP_LIMIT 15 are still read",
       (_raises(lambda: run(_FIX_ROWS)), maxp_limit("#define SCPI_MAXP_LIMIT 15")),
       (False, 15))
    ck("check: a maximum above the bound is refused",
       has(run(_FIX_ROWS.replace("One, .tag = SCPI_MAXP(1)",
                                 "One, .tag = SCPI_MAXP(3)")), "too lenient"),
       True)
    ck("check: a row with no maximum is refused",
       has(run(_FIX_ROWS.replace("One, .tag = SCPI_MAXP(1)", "One")),
           "declares no SCPI_MAXP"), True)
    ck("check: two maxima on one row are refused",
       has(run(_FIX_ROWS.replace("SCPI_MAXP(1)", "SCPI_MAXP(1) | SCPI_MAXP(1)")),
           "more than one SCPI_MAXP"), True)
    ck("check: a placeholder declaring a maximum is refused",
       has(run(_FIX_ROWS.replace("SCPI_NotImplemented,}",
                                 "SCPI_NotImplemented, .tag = SCPI_MAXP(0),}")),
           "placeholder declares"), True)
    ck("check: a bound over the limit is refused",
       has(run(_FIX_ROWS, limit=1), "exceeds SCPI_MAXP_LIMIT"), True)
    ck("check: an unbounded row not listed as unchecked is refused",
       has(run(_FIX_ROWS, unch={}), "unanalysable"), True)
    ck("check: an unbounded row may not declare a maximum",
       has(run(_FIX_ROWS.replace("Loop,}", "Loop, .tag = SCPI_MAXP(1),}")),
           "gives it no maximum, but the row declares SCPI_MAXP(1)"), True)
    ck("check: an unbounded row may declare a REVIEWED maximum",
       run(_FIX_ROWS.replace("Loop,}", "Loop, .tag = SCPI_MAXP(3),}"),
           unch={"A:LOOP = 3": "# reviewed: three at most"}), [])
    ck("check: ...and must declare exactly it",
       has(run(_FIX_ROWS.replace("Loop,}", "Loop, .tag = SCPI_MAXP(2),}"),
               unch={"A:LOOP = 3": "# reviewed"}), "gives it SCPI_MAXP(3)"),
       True)
    ck("check: a reviewed maximum over the limit is refused (codex r3)",
       has(run(_FIX_ROWS.replace("Loop,}", "Loop, .tag = SCPI_MAXP(16),}"),
               unch={"A:LOOP = 16": "# reviewed"}),
           "reviewed maximum 16 exceeds SCPI_MAXP_LIMIT 14"), True)
    ck("check: ...and write refuses to emit one",
       _raises(lambda: write(*_fixture(_FIX_ROWS),
                             unchecked={"A:LOOP = 16": "#"}, limit=14)), True)
    ck("check: write sets a reviewed maximum",
       ".callback = Loop, .tag = SCPI_MAXP(3),}," in write(
           *_fixture(_FIX_ROWS), unchecked={"A:LOOP = 3": "#"}), True)
    for frag, text in (
            (_FIX_ADDR, "takes the address of the reader Body1"),
            ("\nstatic scpi_result_t (*const gReaders[])(scpi_t *) = "
             "{ One };\n", "the reader One is named at file scope"),
            ("\nstatic scpi_bool_t (*gReadParam)(scpi_t *, scpi_parameter_t *, "
             "scpi_bool_t) = SCPI_Parameter;\n",
             "SCPI_Parameter is named at file scope"),
            ("\nvoid Grab(void) { gP = SCPI_Parameter; }\n",
             "takes the address of the reader SCPI_Parameter"),
            ("\n#define READ_INT SCPI_ParamInt32\nstatic scpi_bool_t "
             "(*read_int)(scpi_t *, int32_t *, scpi_bool_t) = READ_INT;\n",
             "READ_INT is named at file scope"),
            ("\n#define READ_INT SCPI_ParamInt32\nvoid GrabM(void) "
             "{ gP = READ_INT; }\n",
             "GrabM takes the address of the reader SCPI_ParamInt32"),
            ("\n#define CAT(a, b) a##b\nvoid GrabP(void) { gP = "
             "CAT(SCPI_Param, Int32); }\n",
             "takes the address of the reader CAT"),
            ("\nstatic scpi_result_t RunP(scpi_t * c, scpi_bool_t (*read)"
             "(scpi_t *, scpi_parameter_t *, scpi_bool_t)) { scpi_parameter_t "
             "p; read(c, &p, TRUE); read(c, &p, TRUE); return 0; }\n"
             "scpi_result_t ViaRunP(scpi_t * context) { return RunP(context, "
             "SCPI_Parameter); }\n",
             "ViaRunP takes the address of the reader SCPI_Parameter"),
            ("\nstatic scpi_result_t Invoke(const scpi_command_t * cmd, "
             "scpi_t * c) { return cmd->callback(c); }\n",
             "Invoke calls a `callback` member with its scpi_t* context"),
            ("\nstatic const scpi_command_t delegates[] = {{.pattern = "
             "\"INNER\", .callback = One}};\nscpi_result_t Delegate(scpi_t * "
             "context) { return delegates[0].callback(context); }\n",
             "the reader One is named at file scope"),
            ("\nstatic const scpi_command_t delegates[] = {{.pattern = "
             "\"INNER\", .callback = One}};\nscpi_result_t Delegate(scpi_t * "
             "context) { return delegates[0].callback(context); }\n",
             "Delegate calls a `callback` member with its scpi_t* context"),
            ("\nvoid Copy(scpi_t * context) { const scpi_command_t *c = "
             "context->param_list.cmd; gFn = c->callback; }\n",
             "uses a command's `callback` other than by comparing it")):
        ck("check: a whole-table fact broken is refused: %s" % text,
           has(run(_FIX_ROWS, extra=frag), text), True)
    # The census (codex r3-r5 were all preprocessor/table obfuscation): one
    # refusal per category, and the shape each category must still allow.
    for frag, text in (
            ("\n#define WHILE while\n", "#define WHILE while -- a statement"),
            ("\n#define for(x) x\n", "#define for"),
            ("\n#define SCPI_ParamFoo(c) One(c)\n",
             "names the parameter API outside libscpi"),
            ("\n#define READ_INT SCPI_ParamInt32\n", "an alias of a reader"),
            ("\n#define CAT(a, b) a##b\nscpi_result_t ViaCat(scpi_t * context) "
             "{ return CAT(Ze, ro)(context); }\n",
             "#define CAT uses ## and is invoked by SCPI code"),
            ("\nstatic const scpi_command_t delegates[] = {{.pattern = \"I\", "
             ".callback = Zero}};\n", "scpi_command_t table delegates"),
            ("\nscpi_result_t Hand(scpi_t * context) { gFnp(context); "
             "return 0; }\n", "Hand hands its context to gFnp"),
            ("\nscpi_result_t Odd2(scpi_t * context) { context->interface->"
             "other(context); return 0; }\n", "Odd2 hands its context to other"),
            ("\nscpi_result_t Ind(scpi_t * context) { (gTab[0])(context); "
             "return 0; }\n", "Ind hands its context to an expression call"),
            ("\n#define DELEGATE(c) ((c)->cmdlist[1].callback(c))\n"
             "scpi_result_t Outer(scpi_t * context) { return DELEGATE(context); "
             "}\n", "#define DELEGATE calls through a member"),
            ("\n#define PAREN(c) (((c)->interface->other)(c))\n"
             "scpi_result_t Pa(scpi_t * context) { return PAREN(context); }\n",
             "#define PAREN calls through a member"),
            ("\n%:define TWICE(e) ((e), (e))\nscpi_result_t Tw(scpi_t * "
             "context) { int32_t v; TWICE(SCPI_ParamInt32(context, &v, TRUE)); "
             "return 0; }\n", "a %: digraph or ??= / ??/ trigraph"),
            ("\n??=define T2(e) e\n", "a %: digraph or ??= / ??/ trigraph"),
            # #1459: a splice inside the spelling. Each passed clean before.
            # The digraph is a phase-3 token, so `%` + splice + `:` is `%:`.
            ("\n%\\\n:define TWICE(e) ((e), (e))\nscpi_result_t Tw2(scpi_t * "
             "context) { int32_t v; TWICE(SCPI_ParamInt32(context, &v, TRUE)); "
             "return 0; }\n", "a %: digraph or ??= / ??/ trigraph"),
            ("\n#def??/\nine T3(e) e\n", "a %: digraph or ??= / ??/ trigraph"),
            ("\n#\\\ndefine READ_INT SCPI_ParamInt32\n", "an alias of a reader"),
            ("\n#def\\\nine READ_INT SCPI_ParamInt32\n", "an alias of a reader"),
            ("\n#define READ_\\\nINT SCPI_ParamInt32\n",
             "#define READ_INT SCPI_ParamInt32 -- an alias of a reader"),
            ("\n#define WHILE whi\\\nle\n", "#define WHILE while -- a statement"),
            # #1459: _DEFINE's greedy `[^\n]*` ate the trailing backslash, so
            # its continuation group matched zero times and every multi-line
            # body was read as its FIRST line. Each of these passed clean.
            ("\n#define DELEGATE2(c) \\\n    ((c)->cmdlist[1].callback(c))\n"
             "scpi_result_t Outer2(scpi_t * context) { return "
             "DELEGATE2(context); }\n", "#define DELEGATE2 calls through a member"),
            ("\n#define CAT2(a, b) \\\n    a##b\nscpi_result_t ViaCat2(scpi_t * "
             "context) { return CAT2(Ze, ro)(context); }\n",
             "#define CAT2 uses ## and is invoked by SCPI code"),
            ("\n#define WHILE \\\n    while\n", "#define WHILE while -- a statement"),
            ("\n#define CAT(a, b) a#\\\n#b\nscpi_result_t ViaCat(scpi_t * "
             "context) { return CAT(Ze, ro)(context); }\n",
             "#define CAT uses ## and is invoked by SCPI code"),
            ("\n#define VIA(c) ((c)->interface->other(c))\n"
             "scpi_result_t Via(scpi_t * context) { VIA(context); return 0; }\n",
             "#define VIA calls through a member")):
        ck("census: refused -- %s" % text, has(run(_FIX_ROWS, extra=frag),
                                                "census: ") and
           has(run(_FIX_ROWS, extra=frag), text), True)
    for frag, why in (
            ("\n#define portCHAR char\n", "a type alias"),
            ("\n#define CAT(a, b) a##b\n", "a ## macro SCPI code never invokes"),
            ("\n#define LOGX(f, ...) Log(f, ##__VA_ARGS__)\nscpi_result_t "
             "ViaLogx(scpi_t * context) { LOGX(\"x\"); return 0; }\n",
             "GNU , ##__VA_ARGS__"),
            ("\nscpi_result_t W(scpi_t * context) { context->interface->"
             "write(context, \"x\", 1); return 0; }\n",
             "libscpi's transport interface"),
            ("\nscpi_result_t M(scpi_t * context) { memset(context, 0, 4); "
             "return 0; }\n", "memset on the context"),
            ("\nstatic const char *pct = \"100%:\";\n",
             "a %: inside a string literal"),
            # #1459: trigraphs are replaced in phase 1, BEFORE the phase-2
            # splice, so a `??=` split by a backslash-newline is never one.
            ("\n?\\\n?=define T2(e) e\n", "`?` + splice + `?=` (phase 1)"),
            ("\n??\\\n=define T2(e) e\n", "`??` + splice + `=` (phase 1)"),
            ("\n#define CALLS(f) f(1)\nscpi_result_t Cl(scpi_t * context) { "
             "return CALLS(abs); }\n",
             "a macro that calls a plain function name (#1442 r7)"),
            ("\n#define LEN(c) ((c)->buffer.length)\nscpi_result_t L(scpi_t * "
             "context) { return LEN(context); }\n",
             "a macro that reads a member, calling nothing")):
        ck("census: allowed -- %s" % why, run(_FIX_ROWS, extra=frag), [])
    for inc, how in (('#include "alias.h"', "whole"),
                     ('#\\\ninclude "alias.h"', "split by a splice (#1459)")):
        s, t = _fixture(_FIX_ROWS, "\n%s\n" % inc)
        s["alias.h"] = "#define READ_INT SCPI_ParamInt32\n"
        ck("census: an #include %s is followed into the header" % how,
           has(check(s, t, unchecked, {}, 14, {},
                     headers={"alias.h": ["alias.h"]}),
               "alias.h: #define READ_INT SCPI_ParamInt32 -- an alias"), True)
    ck("check: a reviewed address-take passes, and stops its taker being a "
       "reader", run(_FIX_ROWS, extra="\nvoid Init(void) { Register(One); }\n",
                     addr={"Init One": "# runs later, never inside a callback"}),
       [])
    ck("check: a stale reviewed address-take is refused",
       has(run(_FIX_ROWS, addr={"Init One": "#"}), "no longer takes"), True)
    ck("check: a stale unchecked entry is refused",
       has(run(_FIX_ROWS, unch={"A:LOOP": "#", "A:GONE": "#"}), "A:GONE"),
       True)
    raw_row = _FIX_ROWS + '\n    {.pattern = "A:RAW", .callback = Raw, .tag = SCPI_MAXP(0),},'
    ck("check: a raw-access callback not listed is refused",
       has(run(raw_row), "raw program data"), True)
    ck("check: a raw-access callback listed with a reason passes",
       run(raw_row, raw={"Raw": "#"}), [])
    ck("check: a stale raw entry is refused",
       has(run(_FIX_ROWS, raw={"Raw": "#"}), "no longer reads raw"), True)
    ck("check: a function-like macro that calls a reader is followed, "
       "not refused", run(_FIX_ROWS, extra="\n#define READ_FN(c) "
                          "SCPI_ParamInt32(c, &x, TRUE)\n"), [])
    ck("check: SCPI_Parameter on a non-scpi_t expression is refused",
       has(run(_FIX_ROWS, extra="\nscpi_result_t Odd(scpi_t * context) "
               "{ scpi_parameter_t p; return SCPI_Parameter(gTable[2], &p, TRUE); }\n"),
           "not its scpi_t* context"), True)
    ck("check: a row not in the one-line shape is refused",
       _raises(lambda: run(_FIX_ROWS + '\n    {.pattern = "A:X",\n     .callback = One,},')),
       True)
    ck("check: a .tag that is not tags and SCPI_MAXP is refused",
       _raises(lambda: run(_FIX_ROWS.replace("SCPI_MAXP(1)", "SCPI_MAXP(1) | 0x100"))),
       True)
    w = write(src, table)
    ck("write: keeps the gate tag and a trailing comment, sets each maximum",
       ('.callback = Two, .tag = SCPI_TAG_STREAM_OK | SCPI_MAXP(2),},' in w and
        '.callback = Loop,},' in w and
        '.callback = One, .tag = SCPI_MAXP(1),},' in w and
        '.callback = Run, .tag = SCPI_MAXP(2),},  // why' in w and
        '.callback = SCPI_NotImplemented,},' in w), True)
    ck("write: is idempotent", write(src, w), w)
    bare = re.sub(r" \| SCPI_MAXP\(\d+\)|, \.tag = SCPI_MAXP\(\d+\)", "", table)
    ck("write: restores every maximum on a table that has none",
       write(src, bare), w)

    with open(SCPI_C, encoding="utf-8", newline="") as fh:
        real_scpi = fh.read()
    with open(GATE_H, encoding="utf-8") as fh:
        limit = maxp_limit(fh.read())
    ck("the real tree is clean",
       check(compiled_sources(), real_scpi, read_list(UNCHECKED),
             read_list(RAW), limit, read_list(ADDR)), [])
    print("self-test: %s" % ("OK" if not failures
                             else "FAIL (%d)" % len(failures)))
    return 1 if failures else 0


def main(argv):
    if "--self-test" in argv:
        return self_test()
    sources = compiled_sources()
    with open(SCPI_C, encoding="utf-8", newline="") as fh:
        scpi_text = fh.read()
    with open(GATE_H, encoding="utf-8") as fh:
        limit = maxp_limit(fh.read())
    if "--write" in argv:
        new = write(sources, scpi_text, read_list(UNCHECKED), read_list(ADDR),
                    limit)
        if new == scpi_text:
            print("no change")
        else:
            with open(SCPI_C, "w", encoding="utf-8", newline="") as fh:
                fh.write(new)
            print("wrote %s" % os.path.relpath(SCPI_C, REPO))
        return 0
    if "--list" in argv:
        graph = Graph(sources, read_list(ADDR))
        for _m, pat, cb, _d, _g, _o in table_rows(scpi_text):
            b, why, raw = graph.bound(cb)
            print("%-3s %-48s %s%s%s" % ("-" if b is None else b, pat, cb,
                                         "  (%s)" % why if why else "",
                                         "  [raw]" if raw else ""))
        return 0
    stats = {}
    problems = check(sources, scpi_text, read_list(UNCHECKED), read_list(RAW),
                     limit, read_list(ADDR), stats=stats)
    print("census: %(units)d SCPI translation units, %(closure)d files in "
          "their include closure, %(defines)d #defines read, %(invoked)d "
          "macros invoked by SCPI code, %(handoffs)d reviewed context "
          "hand-offs" % stats)
    for p in problems:
        print("FAIL: %s" % p)
    print("%s: %d rows, %d problem(s)" % (
        "OK" if not problems else "FAILED", len(table_rows(scpi_text)),
        len(problems)))
    return 1 if problems else 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
