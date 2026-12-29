#!/usr/bin/env python3
"""Pin the #1353 mid-stream command gate to its declared shape.

#1353 refuses every SCPI command not tagged in the command table while a
streaming session is live (SCPI_DispatchEnter, SCPIInterface.c), through one
hook the vendored libscpi parser calls around every callback. The gate is a
small amount of code over a large table, so it can be weakened by editing the
TABLE, which looks like routine maintenance. This checker holds what the
operator ruled and the design recorded (#1353, "outputs allowed, quiet
errors"):

  1. TAGS. A row tagged SCPI_TAG_STREAM_OK is a query, or one of a DECLARED
     set of non-queries (the two stop spellings, the output-write class, the
     live-measurement clears, and the client-session settings). A row tagged SCPI_TAG_SESSION is exactly
     the start family, and SCPI_TAG_STANDBY is exactly SYSTem:POWer:STATe.
     All sets are compared in BOTH directions, so adding a non-query to the
     allowlist, or dropping a stop spelling from it, fails here by name.
     No other SCPI_TAG_* name exists, and no row carries two.
     The STANDBY exemption is VALUE-checked: Enter and Exit share one
     predicate, which passes a STANDBY row only through
     SCPI_GateProgramDataIsZero over the whole program data.
  2. REACH. No STREAM_OK row other than a stop reaches a call the design
     rules out mid-stream: pvPortMalloc, uxTaskGetSystemState, WDRV_*,
     m2m_* (except m2m_wifi_get_state, a struct read), BQ24297_* (I2C) or
     sd_card_manager_* (SPI4, shared with the WINC). Walked over #1277's call
     graph (scpi_nonquery_write.Graph), stopping at libscpi -- whose only way
     back into our code is the transport write that every reply takes.
     Also: every row whose callback reaches Streaming_BeginSessionStart is
     tagged SESSION -- untagged, the gate counts it in flight and the claim
     then refuses it BUSY on every call.
  3. HOOK. processCommand calls SCPI_DispatchEnter before cmd->callback, the
     callback is not reachable on the refusing branch, and SCPI_DispatchExit
     follows the callback. The hooks' prototypes in parser.c match their
     definitions in SCPIInterface.c (parser.c declares them itself, and C does
     not check a declaration against a definition in another file).
  4. QUIET ERRORS. SCPI_USB_Error and SCPI_TCP_Error ask their transport's
     Streaming_Begin*ErrorEcho before any write and return without writing when
     it says no; after the write, a counted echo is released with
     Streaming_ExitGatedCommand (left out, every later START answers BUSY). The
     local prototypes in UsbCdc.c match streaming.h's declarations.

NOT claimed: that a STREAM_OK query is cheap, only that it reaches none of the
named calls; that the gate refuses at runtime (the regression test in
daqifi-python-test-suite does that, on hardware); or anything about a call the
graph cannot resolve (a member call is followed through every assignment the
graph found, as #1277 does).

Run from the repository root:
    python3 tools/lint/scpi_stream_gate.py --self-test
    python3 tools/lint/scpi_stream_gate.py
"""

import argparse
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import scpi_nonquery_write as nqw              # noqa: E402
from cdef import AmbiguousDefinition           # noqa: E402

TAG_STREAM_OK = "SCPI_TAG_STREAM_OK"
TAG_SESSION = "SCPI_TAG_SESSION"
TAG_STANDBY = "SCPI_TAG_STANDBY"
KNOWN_TAGS = frozenset((TAG_STREAM_OK, TAG_SESSION, TAG_STANDBY))

# The non-query rows allowed mid-stream, as the table spells them. A query
# needs no entry here -- it is allowed by being one -- but every NON-query on
# this list is a decision, and adding one is meant to fail until this list
# (and the wiki's "allowed while streaming" column) says so.
STOP_PATTERNS = frozenset((
    "SYSTem:STReam:STOP",
    "SYSTem:StopStreamData",
))
OUTPUT_WRITE_PATTERNS = frozenset((
    "DIO:PORt:DIRection",
    "DIO:PORt:STATe",
    "PWM:CHannel:ENable",
    "PWM:CHannel:FREQuency",
    "PWM:CHannel:DUTY",
    "SOURce:VOLTage:LEVel",
    "CONFigure:DAC:UPDATE",
))
# Live-measurement clears: each resets a counter or latch the running
# session keeps, and clearing it mid-session is the point (the coordinator's
# ruling on #1353 widened the operator's "status and stop" by exactly these).
LIVE_CLEAR_PATTERNS = frozenset((
    "SYSTem:STReam:STATS:CLEar",
    "CONFigure:ADC:THREshold:CLEar",
    "DIO:COUNter:CLEar",
))
# Client-session settings: per-connection state a client sets when it
# discovers or connects to a board, which may still be recording or
# streaming (desktop 3.3.0 sends ECHO -1 before SYSInfoPB? and before STOP).
# Operator decision for v3.10.0. ECHO passes the gate for -1 only: any other
# value makes microrl write the prompt and echo into the transport's ring, so
# SCPI_SetEcho gates those values itself (Streaming_TryEnterGatedCommand).
CLIENT_SESSION_PATTERNS = frozenset((
    "SYSTem:ECHO",
))
STREAM_OK_NONQUERY = STOP_PATTERNS | OUTPUT_WRITE_PATTERNS | \
    LIVE_CLEAR_PATTERNS | CLIENT_SESSION_PATTERNS

# SCPI_TAG_STANDBY: passes mid-stream only with the value 0 (standby ends the
# session); 1 and 2 are refused like an untagged row.
STANDBY_PATTERNS = frozenset((
    "SYSTem:POWer:STATe",
))

# The start family: passes the gate and is not counted as in flight, because
# a running session's own START is a restart (Streaming_BeginSessionStart
# decides it), not a command racing one.
SESSION_PATTERNS = frozenset((
    "SYSTem:STReam:START",
    "SYSTem:StartStreamData",
    "SYSTem:STReam:THRoughput",
    "SYSTem:STReam:WIFI:FINd?",
))

# A floor, so a table that lost its tags (a bad merge, a regex no longer
# matching) is red rather than "every tagged row is fine".
MIN_STREAM_OK_QUERIES = 20

FORBIDDEN = re.compile(
    r"\A(?:pvPortMalloc|uxTaskGetSystemState|WDRV_\w+|m2m_\w+|BQ24297_\w+"
    r"|sd_card_manager_\w+)\Z")
# Accessors whose NAME is in a forbidden class but whose body was read and is
# a state read: no call at all beyond a critical section or a memset. Each is
# re-verified on every run (check_exempt): an exempt accessor that grows any
# other call fails, so an exemption cannot outlive the reading it rests on.
# Paths are relative to firmware/src. m2m_wifi_get_state is the design's own
# exemption (`return gu8WifiState;`).
EXEMPT = {
    "m2m_wifi_get_state":
        "config/default/driver/winc/drv/driver/m2m_wifi.c",
    "WDRV_WINC_Status": "config/default/driver/winc/wdrv_winc.c",
    "WDRV_WINC_OperatingModeGet": "config/default/driver/winc/wdrv_winc.c",
    "sd_card_manager_IsIdle":
        "services/sd_card_services/sd_card_manager.c",
    "sd_card_manager_StartupDiskFull":
        "services/sd_card_services/sd_card_manager.c",
    "sd_card_manager_StartupDirFull":
        "services/sd_card_services/sd_card_manager.c",
    "sd_card_manager_GetWriteMetricsSnapshot":
        "services/sd_card_services/sd_card_manager.c",
    "sd_card_manager_ResetWriteMetrics":
        "services/sd_card_services/sd_card_manager.c",
    # #1167: copies the SD task's last free-space reading under a critical
    # section and ages it with the tick count. No SD/SPI access.
    "sd_card_manager_GetSessionFree":
        "services/sd_card_services/sd_card_manager.c",
    # #1621 (fw#1643 r1): zeroes the ring metrics and bumps a reset epoch in
    # one critical section, stamping the tick. No mutex: the SD task adopts
    # the epoch under its own wMutex at its next add or drain.
    "sd_card_manager_ResetRingMetrics":
        "services/sd_card_services/sd_card_manager.c",
}
# xTaskGetTickCount (#1167): a read of the RTOS tick, no I/O and no blocking.
EXEMPT_BODY_CALLS = frozenset(("taskENTER_CRITICAL", "taskEXIT_CRITICAL",
                               "memset", "sizeof", "xTaskGetTickCount"))

SCPI_C = "firmware/src/services/SCPI/SCPIInterface.c"
PARSER_C = "firmware/src/libraries/scpi/libscpi/src/parser.c"
USBCDC_C = "firmware/src/services/UsbCdc/UsbCdc.c"
WIFI_TCP_C = "firmware/src/services/wifi_services/wifi_tcp_server.c"
STREAMING_H = "firmware/src/services/streaming.h"
GATE_VALUE_H = "firmware/src/services/SCPI/SCPIGateValue.h"

_TAG_NAME = re.compile(r"SCPI_TAG_[A-Z_]+")


def _strip_comments(text):
    """Comments blanked to spaces (offsets kept), strings left intact."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i:j + 1])
            i = j + 1
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def _block(text, open_brace):
    """Index just past the `}` matching text[open_brace] == '{'."""
    depth = 0
    for k in range(open_brace, len(text)):
        if text[k] == "{":
            depth += 1
        elif text[k] == "}":
            depth -= 1
            if depth == 0:
                return k + 1
    return -1


def function_body(text, name):
    """(start, end) of `name`'s definition body in comment-stripped text, or
    None. Refuses (returns None) on a second definition."""
    hits = [m for m in re.finditer(
        r"\b%s\s*\([^;{)]*\)\s*\{" % re.escape(name), text)]
    if len(hits) != 1:
        return None
    start = hits[0].end() - 1
    end = _block(text, start)
    return None if end < 0 else (start, end)


# ---------------------------------------------------------------------------
# 1. tags
# ---------------------------------------------------------------------------
def table_rows(scpi_src):
    """([(pattern, callback, frozenset(tags))], problems)."""
    live = nqw.joined_text(scpi_src)
    rows, problems = [], []
    opens = list(nqw._TABLE_OPEN.finditer(live))
    if not opens:
        return [], ["no scpi_command_t array found in %s" % SCPI_C]
    for m in opens:
        items, bad = nqw._array_items(live, m.end())
        problems.extend(bad)
        for inner in items:
            row = nqw._ITEM_ROW.match(inner)
            if not row:
                continue        # terminator, or refused by #1277's own gate
            pat = (row.group("pat") or row.group("pat2"))[1:-1]
            cb = row.group("cb") or row.group("cb2")
            tags = frozenset(_TAG_NAME.findall(row.group("tag") or ""))
            rows.append((pat, cb, tags))
    if not rows:
        problems.append("the command table parsed to ZERO rows -- this "
                        "checker would examine nothing")
    return rows, problems


def check_tags(rows):
    problems = []
    stream_ok, session, standby, queries = set(), set(), set(), 0
    for pat, cb, tags in rows:
        unknown = tags - KNOWN_TAGS
        if unknown:
            problems.append("%s: unknown tag(s) %s -- the gate knows only %s"
                            % (pat, ", ".join(sorted(unknown)),
                               ", ".join(sorted(KNOWN_TAGS))))
        if len(tags & KNOWN_TAGS) > 1:
            problems.append("%s: carries more than one gate tag (%s)"
                            % (pat, ", ".join(sorted(tags & KNOWN_TAGS))))
        if TAG_STANDBY in tags:
            standby.add(pat)
        if TAG_SESSION in tags:
            session.add(pat)
        if TAG_STREAM_OK in tags:
            if pat.endswith("?"):
                queries += 1
            else:
                stream_ok.add(pat)
    for pat in sorted(stream_ok - STREAM_OK_NONQUERY):
        problems.append(
            "%s: a NON-query tagged SCPI_TAG_STREAM_OK that is not a stop, an "
            "output write, a live-measurement clear or a client-session "
            "setting. Allowing a setter "
            "mid-stream is a "
            "decision (#1353): add it to this checker's declared set and the "
            "wiki's 'allowed while streaming' column, or remove the tag" % pat)
    for pat in sorted(STREAM_OK_NONQUERY - stream_ok):
        why = ("a stop spelling -- stopping must always work"
               if pat in STOP_PATTERNS else "declared allowed mid-stream")
        problems.append("%s: declared allowed mid-stream (%s) but not tagged "
                        "SCPI_TAG_STREAM_OK in the table (or not registered)"
                        % (pat, why))
    for pat in sorted(session - SESSION_PATTERNS):
        problems.append("%s: tagged SCPI_TAG_SESSION but is not the start "
                        "family -- SESSION bypasses the gate AND the in-flight "
                        "count" % pat)
    for pat in sorted(SESSION_PATTERNS - session):
        problems.append("%s: the start family must be tagged SCPI_TAG_SESSION "
                        "(untagged it is refused mid-stream, which turns a "
                        "restart into -221)" % pat)
    for pat in sorted(standby - STANDBY_PATTERNS):
        problems.append("%s: tagged SCPI_TAG_STANDBY, which only "
                        "SYSTem:POWer:STATe may carry -- its value-0 exemption "
                        "means nothing for another command" % pat)
    for pat in sorted(STANDBY_PATTERNS - standby):
        problems.append("%s: must be tagged SCPI_TAG_STANDBY (untagged, "
                        "standby is refused mid-stream; STREAM_OK would let 1 "
                        "and 2 through)" % pat)
    if queries < MIN_STREAM_OK_QUERIES:
        problems.append("only %d queries are tagged SCPI_TAG_STREAM_OK (floor "
                        "%d) -- the tags were probably lost, not trimmed"
                        % (queries, MIN_STREAM_OK_QUERIES))
    return problems, queries, len(stream_ok), len(session)


# ---------------------------------------------------------------------------
# 2. reach
# ---------------------------------------------------------------------------
def build_graph(root):
    g = nqw.Graph()
    refusals = []
    for path in nqw.source_files(root) + nqw.libscpi_files(root):
        rel = os.path.relpath(path, root).replace(os.sep, "/")
        with open(path, encoding="utf-8", errors="replace") as fh:
            try:
                g.add_file(rel, fh.read())
            except AmbiguousDefinition as exc:
                refusals.append("%s: %s" % (rel, exc))
    g.build()
    return g, refusals


def forbidden_reach(g, callback):
    """[(chain, call)] for each forbidden call reachable from `callback`.

    Breadth-first, so the chain reported is a shortest one. libscpi nodes are
    not entered: libscpi reaches our code only through the transport's write
    member, which every reply takes and which is the stream's own path.
    """
    defs = g.by_name.get(callback, ())
    if not defs:
        return None
    starts = [n for n in defs if not nqw._is_libscpi(n[0])]
    if not starts:
        return []           # a libscpi built-in (*IDN?, SYSTem:ERRor?)
    seen = {n: None for n in starts}
    queue = list(starts)
    hits = []
    while queue:
        node = queue.pop(0)
        for name, _, _, _ in nqw._calls(g.bodies.get(node, "")):
            if FORBIDDEN.match(name) and name not in EXEMPT:
                chain, k = [], node
                while k is not None:
                    chain.append(k[1])
                    k = seen[k]
                hits.append((" -> ".join(reversed(chain)), name))
        for callee in sorted(g.edges(node)):
            if callee in seen or nqw._is_libscpi(callee[0]):
                continue
            seen[callee] = node
            queue.append(callee)
    return hits


def check_reach(g, rows):
    """(problems, walked, builtins)."""
    problems, examined, builtins = [], 0, 0
    for pat, cb, tags in rows:
        if TAG_STREAM_OK not in tags or pat in STOP_PATTERNS:
            continue
        hits = forbidden_reach(g, cb)
        if hits is None:
            problems.append("%s: callback %s has no definition in the scan "
                            "set, so what it reaches is unknown" % (pat, cb))
            continue
        if all(nqw._is_libscpi(n[0]) for n in g.by_name.get(cb, ())):
            builtins += 1
        else:
            examined += 1
        for chain, call in sorted(set(hits)):
            problems.append("%s is allowed mid-stream but reaches %s() via %s"
                            % (pat, call, chain))
    return problems, examined, builtins


def check_exempt(src_root):
    """Each EXEMPT accessor's body must still make no call beyond
    EXEMPT_BODY_CALLS."""
    problems = []
    for name, rel in sorted(EXEMPT.items()):
        path = os.path.join(src_root, rel)
        if not os.path.exists(path):
            problems.append("exempt accessor %s: %s not found" % (name, rel))
            continue
        t = _strip_comments(_read(path))
        span = function_body(t, name)
        if span is None:
            problems.append("exempt accessor %s: no single definition in %s"
                            % (name, rel))
            continue
        body = t[span[0] + 1:span[1] - 1]
        calls = set(re.findall(r"\b([A-Za-z_]\w*)\s*\(", body))
        calls -= EXEMPT_BODY_CALLS | {"if", "while", "for", "switch",
                                      "return"}
        if calls:
            problems.append("exempt accessor %s (%s) now calls %s -- it was "
                            "exempted as a pure state read; re-read it and "
                            "either drop the exemption or the new call"
                            % (name, rel, ", ".join(sorted(calls))))
    return problems


START_CLAIM = "Streaming_BeginSessionStart"


def check_session_claimers(g, rows):
    """Every row whose callback reaches Streaming_BeginSessionStart must be
    tagged SCPI_TAG_SESSION.

    An UNTAGGED row is counted in flight by the gate while its callback runs,
    and Streaming_BeginSessionStart refuses BUSY while that count is non-zero
    -- so an untagged command that takes the session-start claim would refuse
    ITSELF, every time. Today only the start family takes it; this keeps a new
    launcher from shipping that way."""
    problems = []
    claim = set(g.by_name.get(START_CLAIM, ()))
    if not claim:
        return ["%s() not found in the call graph" % START_CLAIM]
    for pat, cb, tags in rows:
        if TAG_SESSION in tags:
            continue
        starts = [n for n in g.by_name.get(cb, ())
                  if not nqw._is_libscpi(n[0])]
        seen, queue = set(starts), list(starts)
        while queue:
            node = queue.pop(0)
            if node in claim:
                problems.append(
                    "%s (%s) reaches %s() but is not tagged SCPI_TAG_SESSION: "
                    "the gate would count it in flight and the claim would "
                    "then refuse it BUSY on every call" % (pat, cb, START_CLAIM))
                break
            for callee in g.edges(node):
                if callee not in seen and not nqw._is_libscpi(callee[0]):
                    seen.add(callee)
                    queue.append(callee)
    return problems


# ---------------------------------------------------------------------------
# 3. hook
# ---------------------------------------------------------------------------
_PROTO = r"%s\s*\(([^;{)]*)\)\s*;"


def _norm(sig):
    return re.sub(r"\s*\*\s*", " * ", " ".join(sig.split())).strip()


def check_hook(parser_src, scpi_src):
    problems = []
    p = _strip_comments(parser_src)
    span = function_body(p, "processCommand")
    if span is None:
        return ["processCommand() not found exactly once in %s" % PARSER_C]
    body = p[span[0]:span[1]]
    enter = list(re.finditer(r"if\s*\(\s*!\s*SCPI_DispatchEnter\s*\(\s*"
                             r"context\s*\)\s*\)\s*\{", body))
    calls = list(re.finditer(r"\bcmd\s*->\s*callback\s*\(", body))
    exits = list(re.finditer(r"\bSCPI_DispatchExit\s*\(\s*context\s*\)",
                             body))
    if len(enter) != 1:
        problems.append("processCommand() must contain exactly one "
                        "`if (!SCPI_DispatchEnter(context)) {` (found %d)"
                        % len(enter))
    if len(calls) != 1:
        problems.append("processCommand() must call cmd->callback exactly "
                        "once (found %d)" % len(calls))
    if len(exits) != 1:
        problems.append("processCommand() must call "
                        "SCPI_DispatchExit(context) exactly once (found %d)"
                        % len(exits))
    if not problems:
        e, c, x = enter[0], calls[0], exits[0]
        refuse_end = _block(body, e.end() - 1)
        tail = body[refuse_end:]
        m = re.match(r"\s*else\s*\{", tail)
        if c.start() < e.start():
            problems.append("processCommand() calls cmd->callback BEFORE the "
                            "gate")
        elif c.start() < refuse_end:
            problems.append("processCommand() calls cmd->callback inside the "
                            "gate's REFUSING branch")
        elif m is None:
            problems.append("processCommand(): the gate's refusing branch must "
                            "be followed directly by the `else` that holds the "
                            "callback -- otherwise a refused command still "
                            "runs")
        else:
            else_end = _block(body, refuse_end + m.end() - 1)
            if not (refuse_end < c.start() < else_end):
                problems.append("processCommand(): cmd->callback is not inside "
                                "the gate's `else` branch")
            if not (c.start() < x.start() < else_end):
                problems.append("processCommand(): SCPI_DispatchExit must "
                                "follow cmd->callback inside the same `else` "
                                "branch, or the in-flight count leaks")
    s = _strip_comments(scpi_src)
    for name, ret in (("SCPI_DispatchEnter", "scpi_bool_t"),
                      ("SCPI_DispatchExit", "void")):
        decl = re.findall(r"\b%s\s+" % ret + _PROTO % name, p)
        defn = re.findall(r"\b%s\s+%s\s*\(([^;{)]*)\)\s*\{" % (ret, name), s)
        if len(decl) != 1 or len(defn) != 1:
            problems.append("%s: expected one `%s %s(...)` prototype in "
                            "parser.c and one definition in SCPIInterface.c "
                            "(found %d and %d)" % (name, ret, name, len(decl),
                                                    len(defn)))
        elif _norm(decl[0]) != _norm(defn[0]):
            problems.append("%s: parser.c declares (%s) but SCPIInterface.c "
                            "defines (%s) -- C will link the mismatch silently"
                            % (name, _norm(decl[0]), _norm(defn[0])))
    return problems


# ---------------------------------------------------------------------------
# 4. quiet in-band errors
# ---------------------------------------------------------------------------
def check_value_gate(scpi_src, gate_h):
    """The STANDBY exemption is value-checked, and Enter/Exit agree on it."""
    problems = []
    s = _strip_comments(scpi_src)
    h = _strip_comments(gate_h)
    span = function_body(h, "SCPI_GatePassesUncounted")
    if span is None:
        problems.append("SCPI_GatePassesUncounted() not found exactly once in %s"
                        % GATE_VALUE_H)
    else:
        body = h[span[0]:span[1]]
        if not re.search(r"\(\s*tag\s*&\s*SCPI_TAG_STANDBY\s*\)\s*!=\s*0\s*\)"
                         r"\s*&&\s*SCPI_GateProgramDataIsZero\s*\(\s*data\s*,"
                         r"\s*len\s*\)", body):
            problems.append("SCPI_GatePassesUncounted(): a STANDBY row must pass "
                            "only as `((tag & SCPI_TAG_STANDBY) != 0) && "
                            "SCPI_GateProgramDataIsZero(data, len)` -- otherwise "
                            "POW:STAT 1/2 pass mid-stream")
        first = re.search(r"\(\s*tag\s*&\s*\(([^)]*)\)\s*\)\s*!=\s*0", body)
        if first is None or "SCPI_TAG_STANDBY" in first.group(1):
            problems.append("SCPI_GatePassesUncounted(): its unconditional pass "
                            "must name only SCPI_TAG_STREAM_OK and "
                            "SCPI_TAG_SESSION")
    zspan = function_body(h, "SCPI_GateProgramDataIsZero")
    if zspan is None:
        problems.append("SCPI_GateProgramDataIsZero() not found exactly once in "
                        "%s" % GATE_VALUE_H)
    elif not re.search(r"return\s+digit\s*&&\s*\(\s*i\s*==\s*len\s*\)\s*;",
                       h[zspan[0]:zspan[1]]):
        problems.append("SCPI_GateProgramDataIsZero() no longer ends `return "
                        "digit && (i == len);` -- it must consume the WHOLE "
                        "program data, or `0,1` and `01` would pass")
    uspan = function_body(s, "SCPI_DispatchUncounted")
    if uspan is None:
        problems.append("SCPI_DispatchUncounted() not found exactly once in %s"
                        % SCPI_C)
    else:
        ub = s[uspan[0]:uspan[1]]
        if not re.search(r"SCPI_GatePassesUncounted\s*\(\s*context\s*->\s*"
                         r"param_list\s*\.\s*cmd\s*->\s*tag\s*,\s*lex\s*->\s*"
                         r"buffer\s*,", ub):
            problems.append("SCPI_DispatchUncounted() must pass the row's tag and "
                            "lex->buffer (the START of the program data -- the "
                            "read position has moved by the time Exit runs)")
    for fn, shape, why in (
            ("SCPI_DispatchEnter",
             # #1401: the one block allowed ahead of the pass is the
             # parameter-count refusal, which pushes -108 and returns FALSE --
             # it neither passes nor counts, and a FALSE Enter owes no Exit
             # (parser.c, processCommand).
             r"\{[^{}]*?(?:\bif\s*\(\s*SCPI_ParamCountRefused\s*\([^{};]*\)"
             r"\s*\{\s*SCPI_ErrorPush\s*\(\s*context\s*,\s*"
             r"SCPI_ERROR_PARAMETER_NOT_ALLOWED\s*\)\s*;\s*return\s+FALSE"
             r"\s*;\s*\}[^{}]*?)?"
             r"\bif\s*\(\s*SCPI_DispatchUncounted\s*\(\s*context"
             r"\s*\)\s*\)\s*\{\s*return\s+TRUE\s*;\s*\}",
             "must begin by passing `if (SCPI_DispatchUncounted(context)) "
             "{ return TRUE; }`, preceded at most by the #1401 parameter-count "
             "refusal that pushes -108 and returns FALSE"),
            ("SCPI_DispatchExit",
             r"\bif\s*\(\s*!\s*SCPI_DispatchUncounted\s*\(\s*context\s*\)\s*\)"
             r"\s*\{\s*Streaming_ExitGatedCommand\s*\(\s*\)\s*;\s*\}",
             "must lower the count as `if (!SCPI_DispatchUncounted(context)) "
             "{ Streaming_ExitGatedCommand(); }` -- the same predicate as Enter, "
             "or the in-flight count drifts")):
        span = function_body(s, fn)
        if span is None:
            problems.append("%s() not found exactly once in %s" % (fn, SCPI_C))
            continue
        body = s[span[0]:span[1]]
        hit = (re.match(shape, body, re.S) if fn == "SCPI_DispatchEnter"
               else re.search(shape, body, re.S))
        if hit is None:
            problems.append("%s() %s" % (fn, why))
    return problems


def check_quiet(usb_src, tcp_src, streaming_h):
    """The in-band error line is decided by Streaming_Begin*ErrorEcho, which
    serializes the decision against a START arming (audit r1 of #1353), and a
    counted echo is released after the write. Positions are checked in the
    comment-stripped body of each error callback."""
    problems = []
    for path, src, fn, pred in (
            (USBCDC_C, usb_src, "SCPI_USB_Error", "Streaming_BeginUsbErrorEcho"),
            (WIFI_TCP_C, tcp_src, "SCPI_TCP_Error",
             "Streaming_BeginWifiErrorEcho")):
        t = _strip_comments(src)
        span = function_body(t, fn)
        if span is None:
            problems.append("%s() not found exactly once in %s" % (fn, path))
            continue
        body = t[span[0]:span[1]]
        g = re.search(r"\bif\s*\(\s*!\s*%s\s*\(\s*&\s*(\w+)\s*\)\s*\)\s*\{"
                      % pred, body)
        if g is None:
            problems.append("%s() no longer gates its in-band write on "
                            "`if (!%s(&flag))` -- a refusal mid-stream would put "
                            "an **ERROR line into the data stream (#1353)"
                            % (fn, pred))
            continue
        flag = g.group(1)
        blk_end = _block(body, g.end() - 1)
        if not re.search(r"\breturn\b", body[g.end():blk_end]):
            problems.append("%s(): the `if (!%s(...))` branch does not return, so "
                            "the write below it still runs" % (fn, pred))
        writes = list(re.finditer(r"\b(?:snprintf|\w*[Ww]rite\w*)\s*\(", body))
        if writes and writes[0].start() < g.start():
            problems.append("%s(): its in-band write (%s) comes BEFORE the %s() "
                            "check" % (fn, writes[0].group(0).rstrip("("), pred))
        x = re.search(r"\bif\s*\(\s*%s\s*\)\s*\{\s*Streaming_ExitGatedCommand"
                      r"\s*\(\s*\)\s*;\s*\}" % re.escape(flag), body)
        if x is None:
            problems.append("%s(): a counted echo is never released -- no `if (%s) "
                            "{ Streaming_ExitGatedCommand(); }`, so every START "
                            "after the first idle error answers BUSY" % (fn, flag))
        elif writes and x.start() < writes[-1].start():
            problems.append("%s(): Streaming_ExitGatedCommand() runs BEFORE the "
                            "last write (%s), so a START can arm under the line"
                            % (fn, writes[-1].group(0).rstrip("(")))
    h = _strip_comments(streaming_h)
    u = _strip_comments(usb_src)
    for ret, name in (("bool", "Streaming_BeginUsbErrorEcho"),
                      ("bool", "Streaming_BeginUsbFraming"),
                      ("void", "Streaming_ExitGatedCommand")):
        hd = re.findall(r"\b%s\s+" % ret + _PROTO % name, h)
        ud = re.findall(r"\b%s\s+" % ret + _PROTO % name, u)
        if len(hd) != 1 or len(ud) != 1:
            problems.append("%s: expected one `%s ...` declaration in streaming.h "
                            "and one local prototype in UsbCdc.c (found %d and %d)"
                            % (name, ret, len(hd), len(ud)))
        elif _norm(hd[0]) != _norm(ud[0]):
            problems.append("%s: UsbCdc.c's local prototype (%s) differs from "
                            "streaming.h (%s)" % (name, _norm(ud[0]), _norm(hd[0])))
    return problems


# ---------------------------------------------------------------------------
def _read(path):
    with open(path, encoding="utf-8", errors="replace") as fh:
        return fh.read()


def run(repo, graph=None):
    """(problems, summary)."""
    scpi = _read(os.path.join(repo, SCPI_C))
    rows, problems = table_rows(scpi)
    tp, nq, nn, ns = check_tags(rows)
    problems += tp
    if graph is None:
        graph, refusals = build_graph(os.path.join(repo, "firmware/src"))
        problems += ["graph: %s" % r for r in refusals]
    rp, examined, builtins = check_reach(graph, rows)
    problems += rp
    problems += check_exempt(os.path.join(repo, "firmware/src"))
    problems += check_session_claimers(graph, rows)
    problems += check_hook(_read(os.path.join(repo, PARSER_C)), scpi)
    problems += check_value_gate(scpi, _read(os.path.join(repo, GATE_VALUE_H)))
    problems += check_quiet(_read(os.path.join(repo, USBCDC_C)),
                            _read(os.path.join(repo, WIFI_TCP_C)),
                            _read(os.path.join(repo, STREAMING_H)))
    summary = ("%d STREAM_OK queries + %d declared non-queries, %d SESSION "
               "rows, SYSTem:POWer:STATe passing value 0 only; %d non-stop STREAM_OK callbacks walked clear of %s (%d "
               "more are libscpi built-ins); "
               "processCommand gates before the callback; both transports "
               "keep refusals out of the stream"
               % (nq, nn, ns, examined, "pvPortMalloc/uxTaskGetSystemState/"
                  "WDRV_*/m2m_*/BQ24297_*/sd_card_manager_*", builtins))
    return problems, summary


# ---------------------------------------------------------------------------
_CHECKS = []


def _ck(name, got, want):
    ok = got == want
    _CHECKS.append(ok)
    if not ok:
        print("  self-test FAIL: %s: got %r want %r" % (name, got, want))


def _any(problems, needle):
    return any(needle in p for p in problems)


def self_test(repo):
    """Each check must be GREEN on the real tree and RED on a mutant of it.

    The mutants are applied to the real files' text in memory, so a check
    whose pattern drifted from the code it pins fails the green half here
    instead of passing vacuously in CI.
    """
    real_scpi = _read(os.path.join(repo, SCPI_C))
    # #1401: the mutants below anchor on row text written before rows carried
    # SCPI_MAXP(n). This checker reads gate tags only, so they run on the
    # table with those terms removed -- and the first two checks prove the
    # removal changes no row's gate tags.
    scpi = re.sub(r"\s*\|\s*SCPI_MAXP\(\s*\d+\s*\)|"
                  r"\s*,\s*\.tag\s*=\s*SCPI_MAXP\(\s*\d+\s*\)(?=\s*,?\s*\})",
                  "", real_scpi)
    parser = _read(os.path.join(repo, PARSER_C))
    usb = _read(os.path.join(repo, USBCDC_C))
    tcp = _read(os.path.join(repo, WIFI_TCP_C))
    sh = _read(os.path.join(repo, STREAMING_H))

    def tags_of(src):
        rows, probs = table_rows(src)
        return probs + check_tags(rows)[0]

    def sub(src, old, new, count=1):
        assert src.count(old) >= 1, "self-test anchor missing: %r" % old
        return src.replace(old, new, count)

    _ck("tags: the real table is clean", tags_of(real_scpi), [])
    _ck("tags: SCPI_MAXP terms change no row's gate tags (#1401)",
        (len(table_rows(real_scpi)[0]) > 0 and
         table_rows(real_scpi)[0] == table_rows(scpi)[0] and
         "SCPI_MAXP" in real_scpi and "SCPI_MAXP(" not in
         scpi[scpi.find("scpi_commands[]"):]), True)

    # A setter given the tag.
    m = re.search(r'\{\s*\.pattern\s*=\s*"SYSTem:REboot"\s*,\s*'
                  r'\.callback\s*=\s*\w+\s*,?\s*\}', scpi)
    assert m, "self-test anchor missing: SYSTem:REboot row"
    row = m.group(0)
    mut = scpi.replace(row, row[:-1].rstrip().rstrip(",")
                       + ", .tag = SCPI_TAG_STREAM_OK}")
    _ck("tags: a setter tagged STREAM_OK is refused by name",
        _any(tags_of(mut), "SYSTem:REboot: a NON-query"), True)
    mut = scpi.replace(row, row[:-1].rstrip().rstrip(",")
                       + ", .tag = SCPI_TAG_SESSION}")
    _ck("tags: a non-start row tagged SESSION is refused",
        _any(tags_of(mut), "SYSTem:REboot: tagged SCPI_TAG_SESSION"), True)
    mut = scpi.replace(row, row[:-1].rstrip().rstrip(",")
                       + ", .tag = SCPI_TAG_ANYTIME}")
    _ck("tags: an unknown tag name is refused",
        _any(tags_of(mut), "unknown tag(s) SCPI_TAG_ANYTIME"), True)

    def untag(src, pattern, tag):
        m = re.search(r'(\{\s*\.pattern\s*=\s*"%s"\s*,\s*\.callback\s*=\s*\w+)'
                      r'\s*,\s*\.tag\s*=\s*%s' % (re.escape(pattern), tag), src)
        assert m, "self-test anchor missing: tagged %s" % pattern
        return src[:m.start()] + m.group(1) + src[m.end():]

    _ck("tags: an untagged stop spelling is refused",
        _any(tags_of(untag(scpi, "SYSTem:StopStreamData", TAG_STREAM_OK)),
             "SYSTem:StopStreamData: declared allowed mid-stream (a stop"),
        True)
    _ck("tags: an untagged START is refused",
        _any(tags_of(untag(scpi, "SYSTem:STReam:START", TAG_SESSION)),
             "SYSTem:STReam:START: the start family must be tagged"), True)
    both = sub(scpi, '.tag = SCPI_TAG_SESSION',
               '.tag = SCPI_TAG_SESSION | SCPI_TAG_STREAM_OK')
    _ck("tags: a row with both tags is refused",
        _any(tags_of(both), "carries more than one gate tag"), True)
    stripped = re.sub(r"\s*,\s*\.tag\s*=\s*SCPI_TAG_STREAM_OK", "", scpi)
    _ck("tags: a table that lost its tags is refused (floor)",
        _any(tags_of(stripped), "the tags were probably lost"), True)

    # Hook.
    _ck("hook: the real parser is clean", check_hook(parser, scpi), [])
    _ck("hook: the gate removed is refused",
        _any(check_hook(sub(parser, "if (!SCPI_DispatchEnter(context)) {",
                            "if (0) {"), scpi),
             "exactly one `if (!SCPI_DispatchEnter(context)) {`"), True)
    _ck("hook: Exit removed is refused",
        _any(check_hook(sub(parser, "SCPI_DispatchExit(context);", ";"),
                        scpi), "SCPI_DispatchExit(context) exactly once"),
        True)
    mism = sub(scpi, "void SCPI_DispatchExit(const scpi_t * context) {",
               "void SCPI_DispatchExit(scpi_t * context, int x) {")
    _ck("hook: a prototype/definition mismatch is refused",
        _any(check_hook(parser, mism), "C will link the mismatch"), True)
    pb = _strip_comments(parser)
    e = pb.index("if (!SCPI_DispatchEnter(context)) {")
    blk = _block(pb, pb.index("{", e))
    m = re.match(r"\s*else\s*\{", pb[blk:])
    assert m, "self-test anchor missing: the gate's else"
    noelse = parser[:blk] + parser[blk:].replace(m.group(0), "\n    {", 1)
    _ck("hook: a refusing branch that falls through to the callback is "
        "refused", _any(check_hook(noelse, scpi), "followed directly by the "
                        "`else`"), True)

    # Tags: STANDBY and the live clears.
    gh = _read(os.path.join(repo, GATE_VALUE_H))
    _ck("standby: the real gate is clean", check_value_gate(scpi, gh), [])
    pstat = '{.pattern = "SYSTem:POWer:STATe", .callback = SCPI_SetPowerState'
    _ck("standby: POW:STAT untagged is refused",
        _any(tags_of(sub(scpi, pstat + ", .tag = SCPI_TAG_STANDBY,}",
                         pstat + ",}")), "must be tagged SCPI_TAG_STANDBY"),
        True)
    _ck("standby: POW:STAT tagged STREAM_OK instead is refused",
        _any(tags_of(sub(scpi, pstat + ", .tag = SCPI_TAG_STANDBY,}",
                         pstat + ", .tag = SCPI_TAG_STREAM_OK,}")),
             "must be tagged SCPI_TAG_STANDBY"), True)
    _ck("standby: the tag on another row is refused",
        _any(tags_of(sub(scpi,
                         '{.pattern = "SYSTem:REboot", .callback = SCPI_Reset,}',
                         '{.pattern = "SYSTem:REboot", .callback = SCPI_Reset, '
                         '.tag = SCPI_TAG_STANDBY,}')),
             "which only SYSTem:POWer:STATe may carry"), True)
    _ck("standby: the value check removed is refused",
        _any(check_value_gate(scpi, sub(gh, "SCPI_GateProgramDataIsZero(data, len);",
                                        "true;")), "must pass only as"), True)
    _ck("standby: STANDBY folded into the unconditional pass is refused",
        _any(check_value_gate(scpi, sub(gh,
                                        "(SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION)) != 0) {",
                                        "(SCPI_TAG_STREAM_OK | SCPI_TAG_SESSION | "
                                        "SCPI_TAG_STANDBY)) != 0) {")),
             "must name only"), True)
    _ck("standby: a prefix-only zero test is refused",
        _any(check_value_gate(scpi, sub(gh, "return digit && (i == len);",
                                        "return digit;")),
             "consume the WHOLE"), True)
    _ck("standby: Exit reading the moved read position is refused",
        _any(check_value_gate(sub(scpi, "lex->buffer, len);", "lex->pos, len);"),
                              gh), "lex->buffer"), True)
    _refuse = ("        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);\n"
               "        return FALSE;\n")
    _ck("enter: the #1401 refusal returning TRUE (passing uncounted) is "
        "refused", _any(check_value_gate(sub(scpi, _refuse,
            "        SCPI_ErrorPush(context, SCPI_ERROR_PARAMETER_NOT_ALLOWED);\n"
            "        return TRUE;\n"), gh), "must begin by passing"), True)
    _ck("enter: the #1401 refusal that also counts is refused",
        _any(check_value_gate(sub(scpi, _refuse,
            "        Streaming_EnterGatedCommand();\n" + _refuse), gh),
             "must begin by passing"), True)
    _ck("enter: another block ahead of the pass is refused",
        _any(check_value_gate(sub(scpi,
            "    if (SCPI_DispatchUncounted(context)) {\n",
            "    if (gX) {\n        gY = 1;\n    }\n"
            "    if (SCPI_DispatchUncounted(context)) {\n"), gh),
             "must begin by passing"), True)
    _ck("standby: Exit on a different predicate than Enter is refused",
        _any(check_value_gate(sub(scpi,
                                  "    if (!SCPI_DispatchUncounted(context)) {\n"
                                  "        Streaming_ExitGatedCommand();",
                                  "    if ((context->param_list.cmd->tag & 3) == 0) {\n"
                                  "        Streaming_ExitGatedCommand();"), gh),
             "the same predicate as Enter"), True)
    _ck("tags: a live clear left untagged is refused",
        _any(tags_of(sub(scpi,
                         '"DIO:COUNter:CLEar", .callback = SCPI_DioCounterClear, '
                         '.tag = SCPI_TAG_STREAM_OK,}',
                         '"DIO:COUNter:CLEar", .callback = SCPI_DioCounterClear,}')),
             "DIO:COUNter:CLEar: declared allowed mid-stream"), True)
    _ck("tags: a client-session setting left untagged is refused",
        _any(tags_of(untag(scpi, "SYSTem:ECHO", TAG_STREAM_OK)),
             "SYSTem:ECHO: declared allowed mid-stream"), True)

    # Quiet errors.
    _ck("quiet: the real transports are clean", check_quiet(usb, tcp, sh), [])
    _ck("quiet: USB's predicate check removed is refused",
        _any(check_quiet(sub(usb, "if (!Streaming_BeginUsbErrorEcho(&counted)) {",
                             "if (0) {"), tcp, sh),
             "SCPI_USB_Error() no longer gates"), True)
    _ck("quiet: TCP's predicate check removed is refused",
        _any(check_quiet(usb, sub(tcp,
                                  "if (!Streaming_BeginWifiErrorEcho(&counted)) {",
                                  "if (0) {"), sh),
             "SCPI_TCP_Error() no longer gates"), True)
    fall = re.sub(r"(if \(!Streaming_BeginWifiErrorEcho\(&counted\)\) \{.*?)"
                  r"return 0;", r"\1(void)0;", tcp, count=1, flags=re.S)
    assert fall != tcp, "self-test anchor missing: TCP quiet return"
    _ck("quiet: a quiet branch that falls through to the write is refused",
        _any(check_quiet(usb, fall, sh), "does not return"), True)
    _ck("quiet: USB's release of a counted echo removed is refused",
        _any(check_quiet(sub(usb, "            Streaming_ExitGatedCommand();\n",
                             ""), tcp, sh), "never released"), True)
    rel = ("        if (counted) {\n"
           "            Streaming_ExitGatedCommand();\n"
           "        }\n")
    moved = sub(sub(tcp, rel, ""), "        context->interface->write(",
                rel + "        context->interface->write(")
    _ck("quiet: TCP's release moved above the write is refused",
        _any(check_quiet(usb, moved, sh), "BEFORE the last write"), True)
    _ck("quiet: a drifted local prototype is refused",
        _any(check_quiet(sub(usb, "bool Streaming_BeginUsbErrorEcho(bool* pCounted);",
                             "bool Streaming_BeginUsbErrorEcho(int x);"),
                         tcp, sh), "differs from streaming.h"), True)
    _ck("quiet: a drifted ExitGatedCommand prototype is refused",
        _any(check_quiet(sub(usb, "void Streaming_ExitGatedCommand(void);",
                             "void Streaming_ExitGatedCommand(int x);"),
                         tcp, sh), "differs from streaming.h"), True)

    # Reach, on a fixture graph: the walker must find a forbidden call two
    # hops down, honour the m2m_wifi_get_state exemption, and not enter
    # libscpi.
    g = nqw.Graph()
    g.add_file("services/a.c",
               "static void leaf(void) { BQ24297_Read_I2C(1); }\n"
               "static void mid(void) { leaf(); }\n"
               "void SCPI_BadQ(void) { mid(); }\n"
               "void SCPI_OkQ(void) { m2m_wifi_get_state(); SCPI_ResultInt32(0); }\n")
    g.add_file("libraries/scpi/libscpi/src/x.c",
               "int SCPI_ResultInt32(int v) { pvPortMalloc(4); return v; }\n")
    g.build()
    bad = forbidden_reach(g, "SCPI_BadQ")
    _ck("reach: a forbidden call two hops down is found, with its chain",
        bad, [("SCPI_BadQ -> mid -> leaf", "BQ24297_Read_I2C")])
    _ck("reach: the exemption holds and libscpi is not entered",
        forbidden_reach(g, "SCPI_OkQ"), [])
    rows = [("SYSTem:BAD?", "SCPI_BadQ", frozenset((TAG_STREAM_OK,))),
            ("SYSTem:STReam:STOP", "SCPI_BadQ", frozenset((TAG_STREAM_OK,))),
            ("SYSTem:GONE?", "SCPI_Nowhere", frozenset((TAG_STREAM_OK,)))]
    rp, _, _ = check_reach(g, rows)
    _ck("reach: a tagged query reaching a forbidden call is refused",
        _any(rp, "SYSTem:BAD? is allowed mid-stream but reaches "
             "BQ24297_Read_I2C()"), True)
    _ck("reach: a stop is not walked", _any(rp, "SYSTem:STReam:STOP"), False)
    _ck("reach: an unresolvable callback is refused, not passed",
        _any(rp, "SCPI_Nowhere has no definition"), True)

    # Session claimers: an untagged row reaching the start claim is refused;
    # the same row tagged SESSION is not.
    g2 = nqw.Graph()
    g2.add_file("services/s.c",
                "int Streaming_BeginSessionStart(void) { return 0; }\n"
                "static void launch(void) { Streaming_BeginSessionStart(); }\n"
                "void SCPI_Launcher(void) { launch(); }\n")
    g2.build()
    _ck("claimers: an untagged row reaching the start claim is refused",
        _any(check_session_claimers(
            g2, [("SYSTem:NEW:LAUNch", "SCPI_Launcher", frozenset())]),
            "SYSTem:NEW:LAUNch (SCPI_Launcher) reaches"), True)
    _ck("claimers: the same row tagged SESSION passes",
        check_session_claimers(
            g2, [("SYSTem:NEW:LAUNch", "SCPI_Launcher",
                  frozenset((TAG_SESSION,)))]), [])

    # Exemptions: green on the real tree; an exempt accessor that grows a
    # call is refused. Mutated in a scratch copy of the one file.
    import shutil
    import tempfile
    src_root = os.path.join(repo, "firmware/src")
    _ck("exempt: every exempt accessor is still a pure read",
        check_exempt(src_root), [])
    rel = EXEMPT["sd_card_manager_IsIdle"]
    with tempfile.TemporaryDirectory() as td:
        for r in set(EXEMPT.values()):
            os.makedirs(os.path.dirname(os.path.join(td, r)), exist_ok=True)
            shutil.copy(os.path.join(src_root, r), os.path.join(td, r))
        path = os.path.join(td, rel)
        text = _read(path)
        m = re.search(r"bool sd_card_manager_IsIdle\s*\([^)]*\)\s*\{", text)
        assert m, "self-test anchor missing: sd_card_manager_IsIdle"
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(text[:m.end()] + " SYS_FS_FileSync(0);" + text[m.end():])
        _ck("exempt: an exempt accessor that grows a call is refused",
            _any(check_exempt(td), "sd_card_manager_IsIdle (%s) now calls "
                 "SYS_FS_FileSync" % rel), True)

    print("self-test: %d/%d checks passed" % (sum(_CHECKS), len(_CHECKS)))
    return 0 if all(_CHECKS) else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--repo", default=".", help="repository root")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test(args.repo)
    problems, summary = run(args.repo)
    if problems:
        print("FAIL: #1353 mid-stream command gate")
        for p in problems:
            print("  - %s" % p)
        return 1
    print("OK: %s" % summary)
    return 0


if __name__ == "__main__":
    sys.exit(main())
