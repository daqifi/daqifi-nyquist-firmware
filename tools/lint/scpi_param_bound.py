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

THE BOUND. Every parameter a callback reads goes through libscpi's
SCPI_Parameter (each SCPI_Param* reader calls it). So

  bound(f) = (calls to SCPI_Parameter in f)
           + for each call in f that passes f's own scpi_t* parameter to g:
               bound(g)
           + for each function NAME passed in such a call (a runner like
             SCPI_MemRunClaimed(context, Body, ...)): bound(Body)

UNBOUNDED -- the row declares no maximum and must be listed, with a reason, in
scpi_param_bound-unchecked.txt -- when a counted call sits inside a loop, the
call graph recurses, or the scpi_t* is passed to something this cannot
resolve (a function pointer other than the transport's write/control/error/
flush, which read nothing).

REFUSED OUTRIGHT, because each would let a read reach a callback by a route
the bound does not follow:
  - a SCPI_Parameter call whose first argument is not its function's own
    scpi_t* parameter;
  - a macro whose body calls a SCPI_Param* reader;
  - a callback whose call graph reads libscpi's raw program data
    (lex_state, programData, cmd_raw, scpiLex_*, scpiParser_*) and is not
    listed, with a reason, in scpi_param_bound-raw.txt.

Sources are the files the build compiles (configurations.xml <itemPath>) and
every header under firmware/src that name scpi_t (one that does not defines
no function taking it; leaving it out fails closed, as an unresolved callee),
read through cdef.compiler_view (splices,
comments and literals handled the one way every lint here handles them).
Several definitions of one name (board variants, #if branches) take the
LARGEST bound.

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

PRIMITIVE = "SCPI_Parameter"
# A registered placeholder: it logs "'<pattern>' is registered but not
# implemented" and answers -200 (#806), reading and changing nothing. Its row
# carries NO maximum, so every spelling of it, extra parameters included,
# keeps that documented answer -- the reason for #1401 (state changed before
# the -108) cannot arise in a callback that changes nothing.
PLACEHOLDER = "SCPI_NotImplemented"
TRANSPORT_MEMBERS = frozenset(("write", "control", "error", "flush"))
RAW_ACCESS = re.compile(r"\b(lex_state|programData|cmd_raw|scpiLex_\w+|"
                        r"scpiParser_\w+)\b")
# The C library cannot reach SCPI_Parameter, so a call to one of these reads
# nothing even when the over-approximated "context" set matches an argument
# (a macro's parameters are all treated as contexts).
LIBC = frozenset(("strlen", "strnlen", "strcmp", "strncmp", "strcpy",
                  "strncpy", "strcat", "strncat", "strchr", "strrchr",
                  "strstr", "memcpy", "memmove", "memset", "memcmp",
                  "snprintf", "sprintf", "vsnprintf", "printf", "strtol",
                  "strtoul", "strtod", "atoi", "abs", "labs", "isdigit",
                  "isspace", "isalpha", "toupper", "tolower"))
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
GATE_TOKEN = re.compile(r"SCPI_TAG_[A-Z_]+")
TABLE_OPEN = "static const scpi_command_t scpi_commands[] = {"


class Refused(Exception):
    pass


def maxp_limit(gate_h_text):
    m = re.search(r"#\s*define\s+SCPI_MAXP_LIMIT\s+(\d+)", gate_h_text)
    if not m:
        raise Refused("SCPI_MAXP_LIMIT not found in SCPIGateValue.h")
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
    for m in re.finditer(r"\b(for|while)\s*\(", body):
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
        else:
            end = len(body)     # braceless do: the body is not parsed
        spans.append((m.start(), end))
    for m in re.finditer(r"\bgoto\s+([A-Za-z_]\w*)\s*;", body):
        label = re.search(r"(?<![\w:?])\b%s\s*:(?!:)" % m.group(1), body)
        if label is None:
            spans.append((0, len(body)))
        elif label.start() < m.start():
            spans.append((label.start(), m.end()))
    return spans


def _blank_parens(code):
    """`code` with everything inside parentheses blanked."""
    out, depth = [], 0
    for c in code:
        if c == "(":
            depth += 1
        elif c == ")":
            depth = max(0, depth - 1)
        out.append(" " if depth and c not in "()" else c)
    return "".join(out)


def _scpi_params(params):
    """Names of the scpi_t* parameters in a parameter-list text."""
    return set(re.findall(
        r"\bscpi_t\s*\*\s*(?:const\s+)?([A-Za-z_]\w*)\s*(?:,|$)",
        params or ""))


_SCPI_DECL = re.compile(r"\bscpi_t\b\s*(?:\*\s*(?:const\s+)?)?([A-Za-z_]\w*)\b"
                        r"(?!\s*\()")
_SCPI_CAST = re.compile(r"\(\s*(?:const\s+)?scpi_t\s*\*\s*\)")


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


# An assignment or initializer whose value may be a context: `lhs = [cast]
# [&]name`, where lhs is a name, a member (`.m` / `->m`) or a subscript.
_ASSIGN = re.compile(
    r"(?P<lhs>(?:->|\.)\s*[A-Za-z_]\w*|\]|[A-Za-z_]\w*)\s*=(?![=])\s*"
    r"(?P<rhs>(?:\(\s*(?:const\s+)?[A-Za-z_]\w*(?:\s*\*)*\s*\)\s*)?&?\s*"
    r"[A-Za-z_]\w*(?:\s*\([^;]*?\))?)(?=\s*[;,)}])")
_RETURN = re.compile(
    r"\breturn\s+(?P<rhs>(?:\(\s*(?:const\s+)?[A-Za-z_]\w*(?:\s*\*)*\s*\)"
    r"\s*)?&?\s*[A-Za-z_]\w*)\s*;")
_AGGREGATE = re.compile(r"=\s*\{([^{};]*)\}")
_NOT_TYPES = KEYWORDS | {"return", "else", "case", "goto"}


def _fnptr_params(params):
    """Names of function-pointer parameters: `T (*name)(...)`, or a typedef'd
    pointer whose type name ends _fn / _cb / _body_t."""
    return (set(re.findall(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)", params or "")) |
            set(re.findall(r"\b\w+_(?:fn|cb|body_t)\s+([A-Za-z_]\w*)"
                           r"\s*(?:,|$)", params or "")))


class Graph(object):
    """The call graph over every definition, followed along the context.

    "The context" in a function is: its scpi_t / scpi_t* parameters and
    locals, file-scope scpi_t globals, anything cast to `(scpi_t *)`, and
    whatever _propagate() shows the context can flow into -- a parameter in
    a position some caller passes it in (whatever that parameter's type), a
    local or global alias, a member it was stored in, a function returning
    it. Over-approximating only adds calls to follow, which can only raise a
    bound or make it unresolved -- the safe directions.
    """

    def __init__(self, sources):
        self.defs = {}          # name -> [(file, body_code, params)]
        self.problems = []
        self.skipped = []
        self.scpi_names = set()
        macros = {}
        for path, text in sources.items():
            try:
                view = cdef.compiler_view(text)
            except cdef.AmbiguousDefinition as exc:
                # Fails CLOSED: this file's functions are absent from the
                # graph, so a callee here given the context is unresolved and
                # its row unbounded -- never a silent 0.
                self.skipped.append("%s (%s)" % (path, str(exc)[:80]))
                continue
            for name, start, end in view.spans:
                params = cdef.parameters_before(view.code, start)
                self.defs.setdefault(name, []).append(
                    (path, view.code[start:end], params))
            # File-scope scpi_t declarations only: a local one seeds just its
            # own function (_propagate). A name typed scpi_t in one function
            # says nothing about a same-named variable in another.
            outside = list(view.code)
            for _name, start, end in view.spans:
                outside[start:end] = " " * (end - start)
            # ...and not a prototype's parameter list.
            self.scpi_names.update(_SCPI_DECL.findall(
                _blank_parens("".join(outside))))
            self._macros(path, view.matchmask, macros)
        for name, entries in macros.items():
            if name not in self.defs:
                self.defs[name] = entries
        self.global_ctx = set()     # non-local names a context was stored in
        self.member_ctx = set()     # member names a context was stored in
        self.ctx_returners = set()  # functions that return a context
        self.ctx_users = set()      # functions reaching a NON-local context
        self._propagate()
        self._find_users()
        self._check_primitive_calls()
        self.memo = {}
        self._assumed = set()       # cycle heads provisionally read as 0

    def _macros(self, path, matchmask, macros):
        """Function-like macros become pseudo-definitions, so a macro
        expanding to a reader is followed like a call. Their parameters are
        untyped (`void * p`): one becomes a context only where a call site
        passes a context in that position (Graph._propagate). An OBJECT-like macro that calls a reader is refused: it
        takes no context argument, so its read is on some other context."""
        for m in re.finditer(r"^[ \t]*#[ \t]*define[ \t]+(\w+)(?![\w(])"
                             r"([^\n]*)", matchmask, re.M):
            if re.search(r"\bSCPI_Param\w*\s*\(", m.group(2)):
                self.problems.append(
                    "%s: object-like macro %s calls a SCPI_Param* reader; "
                    "the bound cannot follow that read" % (path, m.group(1)))
        for m in re.finditer(r"^[ \t]*#[ \t]*define[ \t]+(\w+)\(([^)]*)\)"
                             r"([^\n]*)", matchmask, re.M):
            name, mparams, body = m.group(1), m.group(2), m.group(3)
            pseudo = ", ".join("void * %s" % p.strip()
                               for p in mparams.split(",")
                               if re.match(r"^\s*[A-Za-z_]\w*\s*$", p))
            macros.setdefault(name, []).append((path, "{%s;}" % body, pseudo))

    def is_context(self, arg, own):
        if _SCPI_CAST.search(arg):
            return True
        a = arg.strip()
        while a.startswith("(") and a.endswith(")") and \
                _close_paren(a, 0) == len(a) - 1:
            a = a[1:-1].strip()
        # A remaining cast to some other pointer type: `(void *)ctx`.
        a = re.sub(r"^\(\s*(?:const\s+)?[A-Za-z_]\w*(?:\s*\*)+\s*\)\s*",
                   "", a)
        a = a.lstrip("&").strip()
        m = re.match(r"^([A-Za-z_]\w*)\s*\(", a)
        if m and m.group(1) in self.ctx_returners:
            return True
        m = re.search(r"(?:\.|->)\s*([A-Za-z_]\w*)$", a)
        if m and m.group(1) in self.member_ctx:
            return True
        return (a in own or a in self.scpi_names or a in self.global_ctx)

    def own(self, fn, i):
        return self.ctx.get((fn, i), set())

    def _propagate(self):
        """Where the context can flow, to a fixed point. Over-approximating
        only adds calls to follow, so every widening here is safe.

        - by POSITION: a call passing a context in argument k makes the
          callee's parameter k a context, whatever its declared type (a
          `void *p` handed on to another helper is still the context);
        - by ALIAS: `local = [cast] ctx` makes `local` a context in that
          function; a store into a NON-local name or a member makes that
          global / member name a context in EVERY function;
        - by RETURN: a function returning a context makes its calls contexts.
        A store the analysis cannot name -- through a pointer (`*pp = ctx`)
        or inside an aggregate initializer -- marks the function unbounded
        (self.escape)."""
        self.ctx, self.escape = {}, {}
        for fn, entries in self.defs.items():
            for i, (_p, body, params) in enumerate(entries):
                self.ctx[(fn, i)] = (set(_scpi_params(params)) |
                                     set(_SCPI_DECL.findall(body)))
        changed = True
        while changed:
            changed = False
            for fn, entries in self.defs.items():
                for i, (_path, body, params) in enumerate(entries):
                    if self._flow(fn, i, body, params):
                        changed = True

    def _flow(self, fn, i, body, params):
        own = self.ctx[(fn, i)]
        changed = False
        local = set(n for n in _param_names(params) if n)
        for m in _ASSIGN.finditer(body):
            if not self.is_context(m.group("rhs"), own):
                continue
            lhs = m.group("lhs")
            if lhs == "]":
                self.escape[(fn, i)] = "stores its scpi_t* in an array"
                continue
            mm = re.match(r"(?:->|\.)\s*([A-Za-z_]\w*)", lhs)
            if mm:
                if mm.group(1) not in self.member_ctx:
                    self.member_ctx.add(mm.group(1))
                    changed = True
                continue
            before = body[:m.start()].rstrip()
            if before.endswith("*"):
                prev = re.search(r"([A-Za-z_]\w*)\s*\**$", before)
                if not prev or prev.group(1) in _NOT_TYPES:
                    self.escape[(fn, i)] = ("stores its scpi_t* through a "
                                            "pointer")
                    continue
                local.add(lhs)          # `T *lhs = ctx`: a declaration
            elif re.search(r"(?:^|[^\w])([A-Za-z_]\w*)\s*$", before) and \
                    re.search(r"([A-Za-z_]\w*)\s*$", before).group(1) \
                    not in _NOT_TYPES:
                local.add(lhs)          # `T lhs = ctx`: a declaration
            elif re.search(r"\b[A-Za-z_]\w*[\s*]+%s\s*[=;,\[)]" % lhs, body):
                local.add(lhs)          # declared elsewhere in this body
            if lhs in local:
                if lhs not in own:
                    own.add(lhs)
                    changed = True
            elif lhs not in self.global_ctx:
                self.global_ctx.add(lhs)
                changed = True
        for m in _AGGREGATE.finditer(body):
            if any(self.is_context(a, own) for a in _split_args(m.group(1))):
                self.escape[(fn, i)] = ("stores its scpi_t* in an aggregate "
                                        "initializer")
        for m in _RETURN.finditer(body):
            if self.is_context(m.group("rhs"), own) and \
                    fn not in self.ctx_returners:
                self.ctx_returners.add(fn)
                changed = True
        for name, argv, _at, member in self.calls(body, own):
            if name is None or member or name not in self.defs:
                continue
            for k, a in enumerate(argv):
                if not self.is_context(a, own):
                    continue
                for j, (_p2, _b2, params2) in enumerate(self.defs[name]):
                    names = _param_names(params2)
                    if k < len(names) and names[k] and \
                            names[k] not in self.ctx[(name, j)]:
                        self.ctx[(name, j)].add(names[k])
                        changed = True
        return changed

    def _find_users(self):
        """Functions that can reach a context WITHOUT being passed one: they
        name a file-scope or stored-into global context, a member a context
        was stored in, or a function returning one -- or call such a
        function. calls() follows every call to them, arguments or not, so
        `gStash = ctx; Reader();` counts Reader's reads."""
        names = self.scpi_names | self.global_ctx
        pats = []
        if names:
            pats.append(r"\b(?:%s)\b" % "|".join(map(re.escape, sorted(names))))
        if self.member_ctx:
            pats.append(r"(?:\.|->)\s*(?:%s)\b"
                        % "|".join(map(re.escape, sorted(self.member_ctx))))
        if self.ctx_returners:
            pats.append(r"\b(?:%s)\s*\("
                        % "|".join(map(re.escape, sorted(self.ctx_returners))))
        if not pats:
            return
        direct = re.compile("|".join(pats))
        for fn, entries in self.defs.items():
            if any(direct.search(body) for _p, body, _q in entries):
                self.ctx_users.add(fn)
        changed = True
        while changed:
            changed = False
            users = re.compile(r"\b(?:%s)\s*\(" % "|".join(
                map(re.escape, sorted(self.ctx_users))))
            for fn, entries in self.defs.items():
                if fn not in self.ctx_users and \
                        any(users.search(body) for _p, body, _q in entries):
                    self.ctx_users.add(fn)
                    changed = True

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

    def _check_primitive_calls(self):
        for name, defs in self.defs.items():
            if name == PRIMITIVE:
                continue
            for i, (path, body, params) in enumerate(defs):
                own = self.own(name, i)
                for m in re.finditer(r"\b%s\s*\(" % PRIMITIVE, body):
                    close = _close_paren(body, m.end() - 1)
                    first = _split_args(body[m.end():close])[0]
                    if not self.is_context(first, own):
                        self.problems.append(
                            "%s: %s() calls SCPI_Parameter(%s, ...), whose "
                            "first argument is not a scpi_t expression; the "
                            "bound cannot follow that read"
                            % (path, name, first or "?"))

    def calls(self, body, own):
        """(callee, argv, offset, member) for each call in `body` that reads
        a parameter or passes the context. A call whose callee is not a plain
        name -- `table[i](ctx)`, `(*fp)(ctx)` -- yields callee None, which the
        bound treats as unresolved."""
        for m in re.finditer(r"(?:([A-Za-z_]\w*)|([\])]))\s*\(", body):
            name = m.group(1)
            if name in KEYWORDS:
                continue
            open_i = m.end() - 1
            close = _close_paren(body, open_i)
            if close < 0:
                continue
            argv = _split_args(body[open_i + 1:close])
            pre = body[:m.start()].rstrip()
            member = name is not None and (pre.endswith("->") or
                                           pre.endswith("."))
            if (name == PRIMITIVE or name in self.ctx_users or
                    any(self.is_context(a, own) for a in argv)):
                yield name, argv, m.start(), member

    def bound(self, fn, stack=()):
        """(bound or None, why, reads_raw) for the function `fn`.

        Recursion: re-entering `fn` provisionally reads 0 for it. That is
        accepted only if fn's own bound then comes out 0 -- a cycle that
        reads nothing, such as a stop path re-entering itself through a
        reset. Any read on the cycle makes fn unbounded. A value computed
        while an ANCESTOR's provisional 0 is outstanding is a lower bound
        only, so it is returned but not memoised; None is memoised always,
        since nothing raises an unbounded result."""
        if fn in self.memo:
            return self.memo[fn]
        if fn in stack:
            self._assumed.add(fn)
            return (0, "", False)
        before = set(self._assumed)
        b, why, raw = self._bound(fn, stack)
        mine = self._assumed - before
        if fn in mine:
            self._assumed.discard(fn)
            mine.discard(fn)
            if b:
                b, why = None, "recursion through %s with reads on the cycle" % fn
        if b is None or not mine:
            self.memo[fn] = (b, why, raw)
        return (b, why, raw)

    def _bound(self, fn, stack):
        if fn not in self.defs:
            if fn in LIBC:
                return (0, "", False)
            return (None, "unresolved %s" % fn, False)
        best, raw = 0, False
        for i, (_path, body, params) in enumerate(self.defs[fn]):
            if (fn, i) in self.escape:
                return self._set(fn, None, self.escape[(fn, i)], raw)
            own = self.own(fn, i)
            fnp = _fnptr_params(params)
            loops = _loop_spans(body)
            raw = raw or bool(RAW_ACCESS.search(body))
            total = 0
            for name, argv, at, member in self.calls(body, own):
                inloop = any(s <= at < e for s, e in loops)
                if name == PRIMITIVE:
                    if inloop:
                        return self._set(fn, None, "a read in a loop", raw)
                    total += 1
                    continue
                if name is None:
                    return self._set(fn, None, "passes its scpi_t* through "
                                     "an indirect call", raw)
                if member:
                    if name in TRANSPORT_MEMBERS:
                        continue
                    return self._set(fn, None, "passes its scpi_t* to ->%s()"
                                     % name, raw)
                if name in fnp:
                    continue        # a passed-in body: counted at the caller
                for a in argv:
                    if (a in self.defs and a not in (fn, name) and
                            _scpi_params(self.defs[a][0][2])):
                        sub, why, r = self.bound(a, stack + (fn,))
                        raw = raw or r
                        if sub is None:
                            return self._set(fn, None, why, raw)
                        if not sub:
                            continue
                        if inloop:
                            return self._set(fn, None, "%s passed in a loop"
                                             % a, raw)
                        # Counted once per time `name` can invoke it.
                        mult = self.fnptr_mult(name)
                        if mult is None:
                            return self._set(fn, None, "%s passed to %s, "
                                             "whose invocations of it cannot "
                                             "be counted" % (a, name), raw)
                        total += sub * mult
                sub, why, r = self.bound(name, stack + (fn,))
                raw = raw or r
                if sub is None:
                    return self._set(fn, None, why, raw)
                if sub and inloop:
                    return self._set(fn, None, "%s called in a loop" % name,
                                     raw)
                total += sub
            best = max(best, total)
        return self._set(fn, best, "", raw)

    def _set(self, fn, b, why, raw):
        return (b, why, raw)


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


def check(sources, scpi_text, unchecked, raw_ok, limit):
    graph = Graph(sources)
    problems = list(graph.problems)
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
            if pat not in unchecked:
                problems.append(
                    "%s (%s): no bound (%s) -- list it in "
                    "scpi_param_bound-unchecked.txt with a reason, and declare "
                    "no SCPI_MAXP" % (pat, cb, why))
            elif declared is not None:
                problems.append("%s: unbounded (%s) but declares "
                                "SCPI_MAXP(%d)" % (pat, why, declared))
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
    for k in sorted(set(unchecked) - seen_unchecked):
        problems.append("scpi_param_bound-unchecked.txt lists %s, which is "
                        "bounded or no longer a row" % k)
    for k in sorted(set(raw_ok) - seen_raw):
        problems.append("scpi_param_bound-raw.txt lists %s, whose call graph "
                        "no longer reads raw program data" % k)
    return problems


def write(sources, scpi_text):
    """`scpi_text` with every row's SCPI_MAXP set to its bound (removed for an
    unbounded row), gate tags kept in their order."""
    graph = Graph(sources)
    if graph.problems:
        raise Refused("; ".join(graph.problems))
    out, last = [], 0
    for m, _pat, cb, _declared, gate, off in table_rows(scpi_text):
        b, _why, _raw = graph.bound(cb)
        if cb == PLACEHOLDER:
            b = None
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
scpi_result_t Unres(scpi_t * context) { return SomethingElse(context); }
scpi_result_t Ptr(scpi_t * context) { return gTable[0](context); }
scpi_result_t Member(scpi_t * context) { return gOps->run(context); }
scpi_result_t Raw(scpi_t * context) { return context->parser_state.programData.len > 0; }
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
static scpi_result_t Thrice(scpi_t * context, scpi_result_t (*body)(scpi_t *)) { for (int i = 0; i < 3; i++) { body(context); } return 0; }
scpi_result_t RunLoop(scpi_t * context) { return Thrice(context, Body1); }
static scpi_result_t Keep(scpi_t * context, scpi_result_t (*body)(scpi_t *)) { gSaved = body; return 0; }
scpi_result_t RunKept(scpi_t * context) { return Keep(context, Body1); }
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
scpi_result_t CycA(scpi_t * context) { return CycB(context); }
scpi_result_t CycB(scpi_t * context) { int32_t v; SCPI_ParamInt32(context, &v, TRUE); return CycA(context); }
static void QuietA(scpi_t * context) { QuietB(context); }
static void QuietB(scpi_t * context) { if (gFlag) { QuietA(context); } }
scpi_result_t QuietRow(scpi_t * context) { int32_t v; SCPI_ParamInt32(context, &v, TRUE); QuietA(context); return 0; }
#if NQ3
scpi_result_t Variant(scpi_t * context) { int32_t a; SCPI_ParamInt32(context, &a, TRUE); return 0; }
#else
scpi_result_t Variant(scpi_t * context) { int32_t a, b; SCPI_ParamInt32(context, &a, TRUE); SCPI_ParamInt32(context, &b, TRUE); return 0; }
#endif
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
    g = Graph(src)
    ck("bound: a direct read is 1", g.bound("One")[0], 1)
    ck("bound: a helper whose scpi_t* is named ctx is followed",
       g.bound("Two")[0], 2)
    ck("bound: a transport write reads nothing", g.bound("Zero")[0], 0)
    ck("bound: a read in a loop is unbounded", g.bound("Loop")[0], None)
    ck("bound: a runner's passed-in body is counted", g.bound("Run")[0], 2)
    ck("bound: an unresolved callee given the context is unbounded",
       g.bound("Unres")[0], None)
    ck("bound: a call through a table pointer is unbounded",
       g.bound("Ptr")[0], None)
    ck("bound: a non-transport member call is unbounded",
       g.bound("Member")[0], None)
    ck("bound: recursion is unbounded", g.bound("Rec")[0], None)
    ck("bound: two variants take the larger", g.bound("Variant")[0], 2)
    ck("bound: a void* callee casting back to scpi_t* is counted",
       g.bound("ViaVoid")[0], 1)
    ck("bound: a result macro reads nothing", g.bound("ViaMacro")[0], 0)
    ck("bound: a libc call inside a macro reads nothing",
       g.bound("ViaLibc")[0], 0)
    ck("bound: a macro expanding to a reading helper is counted",
       g.bound("ViaMacroRead")[0], 1)
    ck("bound: raw program-data access is reported", g.bound("Raw")[2], True)
    # codex audit r1 (#1442): each shape below once certified too LOW a bound.
    ck("bound: a passed-in body run twice counts twice",
       g.bound("RunTwice")[0], 2)
    ck("bound: a passed-in body run in a loop is unbounded",
       g.bound("RunLoop")[0], None)
    ck("bound: a passed-in body the runner only stores is unbounded",
       g.bound("RunKept")[0], None)
    ck("bound: a void* alias of the context is followed",
       g.bound("Alias")[0], 1)
    ck("bound: an alias handed to a void* callee is followed",
       g.bound("AliasCallee")[0], 1)
    ck("bound: a void* parameter passed on to another helper is followed",
       g.bound("PassThrough")[0], 1)
    ck("bound: a context stored in a global and read elsewhere is counted",
       g.bound("ViaGlobal")[0], 1)
    ck("bound: a context stored in a member and read elsewhere is counted",
       g.bound("ViaMember")[0], 1)
    ck("bound: a context stored through a pointer is unbounded",
       g.bound("ViaDeref")[0], None)
    ck("bound: a context in an aggregate initializer is unbounded",
       g.bound("ViaInit")[0], None)
    ck("bound: a context returned by a helper is followed",
       g.bound("ViaReturn")[0], 1)
    ck("bound: a braceless do/while is a loop", g.bound("DoBare")[0], None)
    ck("bound: a braceless nested for is a loop",
       g.bound("ForNested")[0], None)
    ck("bound: a backward goto is a loop", g.bound("GotoBack")[0], None)
    ck("bound: a forward goto is not a loop", g.bound("GotoFwd")[0], 1)
    ck("bound: a cycle that reads nothing is bounded",
       g.bound("QuietRow")[0], 1)
    ck("bound: a cycle with a read on it is unbounded",
       g.bound("CycA")[0], None)
    ck("bound: ...and its other member, asked AFTER the head, is unbounded "
       "too (no lower bound memoised under the head's provisional 0)",
       g.bound("CycB")[0], None)
    ck("check: a correct table is clean, and a commented row is not a row",
       check(src, table, unchecked, {}, 14), [])

    def run(rows, unch=None, raw=None, extra="", limit=14):
        s, t = _fixture(rows, extra)
        return check(s, t, unchecked if unch is None else unch, raw or {},
                     limit)

    def has(problems, text):
        return any(text in p for p in problems)

    ck("check: a maximum below the bound is refused",
       has(run(_FIX_ROWS.replace("Run, .tag = SCPI_MAXP(2)",
                                 "Run, .tag = SCPI_MAXP(1)")),
           "a VALID command would be refused"), True)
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
       has(run(_FIX_ROWS, unch={}), "no bound"), True)
    ck("check: an unbounded row may not declare a maximum",
       has(run(_FIX_ROWS.replace("Loop,}", "Loop, .tag = SCPI_MAXP(1),}")),
           "unbounded"), True)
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
    ck("check: an object-like macro that calls a reader is refused",
       has(run(_FIX_ROWS, extra="\n#define READ_IT SCPI_ParamInt32(gCtx, &x, TRUE)\n"),
           "macro READ_IT"), True)
    ck("check: a function-like macro that calls a reader is followed, "
       "not refused", run(_FIX_ROWS, extra="\n#define READ_FN(c) "
                          "SCPI_ParamInt32(c, &x, TRUE)\n"), [])
    ck("check: SCPI_Parameter on a non-scpi_t expression is refused",
       has(run(_FIX_ROWS, extra="\nscpi_result_t Odd(scpi_t * context) "
               "{ scpi_parameter_t p; return SCPI_Parameter(gTable[2], &p, TRUE); }\n"),
           "not a scpi_t expression"), True)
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
             read_list(RAW), limit), [])
    print("self-test: %s" % ("OK" if not failures
                             else "FAIL (%d)" % len(failures)))
    return 1 if failures else 0


def main(argv):
    if "--self-test" in argv:
        return self_test()
    sources = compiled_sources()
    with open(SCPI_C, encoding="utf-8", newline="") as fh:
        scpi_text = fh.read()
    if "--write" in argv:
        new = write(sources, scpi_text)
        if new == scpi_text:
            print("no change")
        else:
            with open(SCPI_C, "w", encoding="utf-8", newline="") as fh:
                fh.write(new)
            print("wrote %s" % os.path.relpath(SCPI_C, REPO))
        return 0
    if "--list" in argv:
        graph = Graph(sources)
        for _m, pat, cb, _d, _g, _o in table_rows(scpi_text):
            b, why, raw = graph.bound(cb)
            print("%-3s %-48s %s%s%s" % ("-" if b is None else b, pat, cb,
                                         "  (%s)" % why if why else "",
                                         "  [raw]" if raw else ""))
        return 0
    with open(GATE_H, encoding="utf-8") as fh:
        limit = maxp_limit(fh.read())
    problems = check(sources, scpi_text, read_list(UNCHECKED), read_list(RAW),
                     limit)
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
