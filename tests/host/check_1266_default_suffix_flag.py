#!/usr/bin/env python3
"""#1266/#1351: the default name ("DAQiFi") is reported as the name the WINC
will use -- "DAQiFi-XXXX" from the MAC -- or as nothing before the MAC is known,
on every interface.

HISTORY. #1266 hid the bare default behind a flag, "has the suffix been
applied?", set where the WINC applies it and cleared wherever the WINC closes.
#1351: that flag goes stale the moment the bare default is written BACK while
Wi-Fi is up (LAN:SSID "DAQiFi", LAN:FACRESET, LAN:LOAD): the flag still says
"applied", so every reporter printed the bare name although the next Wi-Fi
start uses the suffixed one. The fix derives the reported name from the VALUE
each time: wifi_manager_ReportedName() gives exactly "DAQiFi" the MAC suffix
cached since boot, or "" while no MAC has been read. The MAC is the WINC's own,
so the cache is NOT cleared when the WINC closes.

WHY A SOURCE CHECK. wifi_manager.c and the reporters are not host-includable
(FreeRTOS, Harmony, the WINC driver), and the properties are about WHO writes
the cache and WHICH reporters go through the helper -- no test that merely
calls the helper reaches that. The behaviour is exercised on hardware by the
test suite's test_1351.

THE INVARIANT pinned here:
  wifi_manager.c
    * gDefaultNameSuffixKnown is declared once and has exactly TWO writers:
      `= true` in ApplyDefaultSuffixAndDeviceName, `= false` in
      wifi_manager_BootInit (retained RAM, #409). A clear where the WINC closes
      -- #1266's old sites -- would hide the name again after a close, and a
      third writer of any kind fails the COUNT.
    * In ApplyDefaultSuffixAndDeviceName the suffix is copied into
      gDefaultNameSuffix BEFORE the set, both inside one
      taskENTER_CRITICAL/taskEXIT_CRITICAL pair, so a reader never sees
      "known" with a half-written suffix.
    * wifi_manager_ReportedName compares against "DAQiFi", copies the flag and
      the suffix inside one critical section, and returns "" when the flag is
      false.
  reporters -- each must pass its value through wifi_manager_ReportedName:
    * SCPI_LANSsidGet (LAN:SSID?) and SCPI_LANHostnameGet (LAN:HOST?)
    * the ssid and host_name cases of the SYSInfoPB encoder
    * SCPI_SysInfoTextGet's SSID line (SYSTem:INFo?)
  and the retired #1266 predicate is gone from every one of them.

Comments are STRIPPED before any check (string- and char-literal aware): the
prose around this fix names every identifier looked for, so a raw search would
be satisfied by the paragraphs explaining the fix instead of by the fix.

Usage:
    check_1266_default_suffix_flag.py --src <wifi_manager.c> --scpilan <SCPILAN.c>
        --pbenc <NanoPB_Encoder.c> --iface <SCPIInterface.c> [--mutants]
    check_1266_default_suffix_flag.py --self-test
"""
import argparse
import re
import sys

FLAG = "gDefaultNameSuffixKnown"
SUFFIX = "gDefaultNameSuffix"
HELPER = "wifi_manager_ReportedName"
RETIRED = ("gDefaultSuffixApplied", "wifi_manager_IsDefaultSsidSuffixPending")


def strip_comments(src, keep_strings=False):
    """Remove // and /* */ comments, leaving string and char literals intact.
    Newlines are preserved so line geometry survives. String CONTENT is
    blanked unless keep_strings: a structural check must not be satisfied by
    a quoted assignment, but a check about a literal needs to see it."""
    out = []
    i, n = 0, len(src)
    while i < n:
        c = src[i]
        two = src[i:i + 2]
        if two == "//":
            while i < n and src[i] != "\n":
                i += 1
        elif two == "/*":
            i += 2
            while i < n and src[i:i + 2] != "*/":
                out.append("\n" if src[i] == "\n" else " ")
                i += 1
            i += 2
            out.append(" ")
        elif c in "\"'":
            q = c
            out.append(c)
            i += 1
            while i < n and src[i] != q:
                # blank the CONTENT: an assignment quoted in a string is not a
                # writer, and a literal must not satisfy a structural check.
                if src[i] == "\\":
                    out.append(src[i] if keep_strings else " ")
                    i += 1
                out.append(src[i] if keep_strings or src[i] == "\n" else " ")
                i += 1
            out.append(q)
            i += 1
        else:
            out.append(c)
            i += 1
    return "".join(out)


def brace_body(code, start):
    """Text of the {...} block whose '{' is the first one at or after start."""
    i = code.index("{", start)
    depth = 0
    for j in range(i, len(code)):
        if code[j] == "{":
            depth += 1
        elif code[j] == "}":
            depth -= 1
            if depth == 0:
                return code[i:j + 1]
    raise ValueError("unbalanced braces")


def function_body(code, signature_re):
    ms = list(re.finditer(signature_re, code, re.M))
    if len(ms) != 1:
        raise ValueError("expected exactly one definition of %r, found %d"
                         % (signature_re, len(ms)))
    return brace_body(code, ms[0].end())


def case_body(code, label):
    """Body of `case <label>:` up to the next top-level `case`/`default` of the
    same switch (brace depth 0 relative to the case)."""
    ms = list(re.finditer(r"\bcase\s+%s\s*:" % re.escape(label), code))
    if len(ms) != 1:
        raise ValueError("expected exactly one `case %s:`, found %d"
                         % (label, len(ms)))
    i = ms[0].end()
    depth = 0
    j = i
    while j < len(code):
        ch = code[j]
        if ch == "{":
            depth += 1
        elif ch == "}":
            if depth == 0:
                break
            depth -= 1
        elif depth == 0 and re.match(r"(case\s+\w+\s*:|default\s*:)", code[j:]):
            break
        j += 1
    return code[i:j]


ASSIGN = re.compile(r"\b%s\s*=\s*(true|false)\s*;" % FLAG)
CRIT_IN = "taskENTER_CRITICAL()"
CRIT_OUT = "taskEXIT_CRITICAL()"


def _critical_spans(body):
    """(start, end) of each taskENTER_CRITICAL ... taskEXIT_CRITICAL pair."""
    spans, pos = [], 0
    while True:
        i = body.find(CRIT_IN, pos)
        if i < 0:
            return spans
        j = body.find(CRIT_OUT, i)
        if j < 0:
            return spans
        spans.append((i, j))
        pos = j + 1


def _inside_one(spans, *offsets):
    return any(all(s < o < e for o in offsets) for s, e in spans)


def check_wifi(src):
    problems = []
    code = strip_comments(src)
    for r in RETIRED:
        if re.search(r"\b%s\b" % r, code):
            problems.append("wifi_manager.c: retired #1266 name %s is back" % r)

    decl = len(re.findall(r"\bbool\s+%s\s*=\s*false\s*;" % FLAG, code))
    if decl != 1:
        problems.append("expected exactly one declaration of %s, found %d"
                        % (FLAG, decl))
    writers = len(ASSIGN.findall(code)) - decl
    if writers != 2:
        problems.append("expected exactly 2 writers of %s (the set in "
                        "ApplyDefaultSuffixAndDeviceName, the BootInit clear), "
                        "found %d" % (FLAG, writers))

    def body_of(label, sig):
        try:
            return function_body(code, sig)
        except ValueError as e:
            problems.append("%s: %s" % (label, e))
            return None

    apply_b = body_of("ApplyDefaultSuffixAndDeviceName",
                      r"^static\s+void\s+ApplyDefaultSuffixAndDeviceName\s*\([^)]*\)\s*")
    if apply_b is not None:
        got = ASSIGN.findall(apply_b)
        if got != ["true"]:
            problems.append("ApplyDefaultSuffixAndDeviceName must contain exactly "
                            "one `%s = true;`, found %r" % (FLAG, got))
        m = ASSIGN.search(apply_b)
        c = re.search(r"\bmemcpy\s*\(\s*%s\s*," % SUFFIX, apply_b)
        if not c:
            problems.append("ApplyDefaultSuffixAndDeviceName must copy the suffix "
                            "into %s" % SUFFIX)
        elif m:
            if c.start() > m.start():
                problems.append("ApplyDefaultSuffixAndDeviceName: the suffix must "
                                "be copied BEFORE %s is set" % FLAG)
            if not _inside_one(_critical_spans(apply_b), c.start(), m.start()):
                problems.append("ApplyDefaultSuffixAndDeviceName: the suffix copy "
                                "and the set must share ONE critical section")

    boot_b = body_of("wifi_manager_BootInit",
                     r"^void\s+wifi_manager_BootInit\s*\(\s*void\s*\)\s*")
    if boot_b is not None and ASSIGN.findall(boot_b) != ["false"]:
        problems.append("wifi_manager_BootInit must contain exactly one "
                        "`%s = false;`" % FLAG)

    helper_b = body_of(HELPER, r"^const\s+char\s*\*\s*%s\s*\([^)]*\)\s*" % HELPER)
    try:
        helper_lit = function_body(strip_comments(src, keep_strings=True),
                                   r"^const\s+char\s*\*\s*%s\s*\([^)]*\)\s*" % HELPER)
    except ValueError:
        helper_lit = ""
    if helper_b is not None:
        if not re.search(r'\bstrcmp\s*\(\s*name\s*,\s*"DAQiFi"\s*\)', helper_lit):
            problems.append('%s must compare the value against "DAQiFi"' % HELPER)
        r_flag = re.search(r"=\s*%s\s*;" % FLAG, helper_b)
        r_suf = re.search(r"\bmemcpy\s*\([^;]*\b%s\b" % SUFFIX, helper_b)
        if not (r_flag and r_suf):
            problems.append("%s must copy both %s and %s" % (HELPER, FLAG, SUFFIX))
        elif not _inside_one(_critical_spans(helper_b), r_flag.start(), r_suf.start()):
            problems.append("%s: the flag and the suffix must be read inside ONE "
                            "critical section" % HELPER)
        if not re.search(r'if\s*\(\s*!\s*known\b[^{]*\{[^}]*return\s*""\s*;',
                         helper_b):
            problems.append('%s must return "" while the MAC is not known' % HELPER)
    return problems


def _routes(label, body, field, problems):
    if body is None:
        return
    for r in RETIRED:
        if re.search(r"\b%s\b" % r, body):
            problems.append("%s: still uses the retired %s" % (label, r))
    if not re.search(r"\b%s\s*\(\s*[\w>.-]*\b%s\b" % (HELPER, field), body):
        problems.append("%s must pass its %s through %s" % (label, field, HELPER))


def writer_case(code, label, field, name, problems):
    """Body of the ONE `case <label>:` that writes <field>. The encoder has a
    case per field in its size pass too; that one writes nothing."""
    pat = re.compile(r"\bcase\s+%s\s*:" % re.escape(label))
    starts = [m.start() for m in pat.finditer(code)] + [len(code)]
    field_re = re.compile(r"\b%s\s*\.\s*%s\b" % tuple(field.split(".")))
    hits = []
    for i in range(len(starts) - 1):
        # cut at the next same label so case_body sees exactly one
        body = case_body(code[starts[i]:starts[i + 1]], label)
        if field_re.search(body):
            hits.append(body)
    if len(hits) != 1:
        problems.append("%s: expected exactly one `case %s:` writing %s, found %d"
                        % (name, label, field, len(hits)))
        return None
    return hits[0]


def check_reporters(scpilan, pbenc, iface):
    problems = []
    lan = strip_comments(scpilan)
    pb = strip_comments(pbenc)
    ifc = strip_comments(iface)

    def fbody(code, label, sig):
        try:
            return function_body(code, sig)
        except ValueError as e:
            problems.append("%s: %s" % (label, e))
            return None

    def cbody(code, label, case):
        try:
            return case_body(code, case)
        except ValueError as e:
            problems.append("%s: %s" % (label, e))
            return None

    _routes("SCPI_LANSsidGet",
            fbody(lan, "SCPI_LANSsidGet", r"^scpi_result_t\s+SCPI_LANSsidGet\s*\([^)]*\)\s*"),
            "ssid", problems)
    _routes("SCPI_LANHostnameGet",
            fbody(lan, "SCPI_LANHostnameGet", r"^scpi_result_t\s+SCPI_LANHostnameGet\s*\([^)]*\)\s*"),
            "hostName", problems)
    _routes("SYSInfoPB ssid", writer_case(pb, "DaqifiOutMessage_ssid_tag",
            "message.ssid", "SYSInfoPB ssid", problems), "ssid", problems)
    _routes("SYSInfoPB host_name", writer_case(pb, "DaqifiOutMessage_host_name_tag",
            "message.host_name", "SYSInfoPB host_name", problems), "hostName", problems)
    info = fbody(strip_comments(iface, keep_strings=True), "SCPI_SysInfoTextGet",
                 r"^static\s+scpi_result_t\s+SCPI_SysInfoTextGet\s*\([^)]*\)\s*")
    if info is not None:
        # the line that prints the SSID must route it, not print it raw
        m = re.search(r'"[^"]*SSID: %s[^"]*"(.*?);', info, re.S)
        if not m:
            problems.append("SCPI_SysInfoTextGet: SSID line not found")
        elif not re.search(r"\b%s\s*\(\s*pWifiSettings->ssid\b" % HELPER, m.group(1)):
            problems.append("SCPI_SysInfoTextGet: the SSID line must print "
                            "%s(pWifiSettings->ssid, ...)" % HELPER)
    for label, code in (("SCPILAN.c", lan), ("NanoPB_Encoder.c", pb),
                        ("SCPIInterface.c", ifc)):
        for r in RETIRED:
            if re.search(r"\b%s\b" % r, code):
                problems.append("%s: retired #1266 name %s is back" % (label, r))
    return problems


def check(wifi, scpilan, pbenc, iface):
    return check_wifi(wifi) + check_reporters(scpilan, pbenc, iface)


# (file key, anchor, replacement) applied to the REAL sources; each must turn
# the check red. Anchors are matched with the file's own line endings.
MUTANTS = {
    "drop the set (name never known)": (
        "wifi", "    gDefaultNameSuffixKnown = true;\n", ""),
    "drop the BootInit scrub": (
        "wifi", "    gDefaultNameSuffixKnown = false;  // #1351", "    // dropped"),
    "clear where the WINC closes (#1266's old site)": (
        "wifi", "            mdns_responder_Stop();       // #345",
        "            gDefaultNameSuffixKnown = false;\n            mdns_responder_Stop();       // #345"),
    "set before the suffix is copied": (
        "wifi",
        "    memcpy(gDefaultNameSuffix, macSuffix, sizeof(gDefaultNameSuffix));\n    gDefaultNameSuffixKnown = true;",
        "    gDefaultNameSuffixKnown = true;\n    memcpy(gDefaultNameSuffix, macSuffix, sizeof(gDefaultNameSuffix));"),
    "reader outside the critical section": (
        "wifi",
        "    taskENTER_CRITICAL();\n    known = gDefaultNameSuffixKnown;",
        "    known = gDefaultNameSuffixKnown;\n    taskENTER_CRITICAL();"),
    "unknown MAC reports the bare value": (
        "wifi", "        // The MAC has not been read since boot: the name is not known yet.\n        return \"\";",
        "        return name;"),
    "LAN:SSID? prints the raw ssid": (
        "scpilan", "wifi_manager_ReportedName(pWifiSettings->ssid, nameBuf, sizeof(nameBuf)));",
        "pWifiSettings->ssid);"),
    "LAN:HOST? prints the raw host name": (
        "scpilan", "? wifi_manager_ReportedName(pWifi->hostName, nameBuf, sizeof(nameBuf))",
        "? pWifi->hostName"),
    "SYSInfoPB ssid copies the raw ssid": (
        "pbenc", "wifi_manager_ReportedName(wifiSettings->ssid,",
        "(void)nameBuf, (wifiSettings->ssid);//("),
    "SYSInfoPB host_name copies the raw host name": (
        "pbenc", "wifi_manager_ReportedName(wifiSettings->hostName,",
        "(void)nameBuf, (wifiSettings->hostName);//("),
    "INFo? prints the raw ssid": (
        "iface", "wifi_manager_ReportedName(pWifiSettings->ssid, nameBuf, sizeof(nameBuf)));",
        "pWifiSettings->ssid);"),
}


def mutate(src, old, new):
    nl = "\r\n" if "\r\n" in src else "\n"
    old = old.replace("\n", nl)
    new = new.replace("\n", nl)
    if src.count(old) != 1:
        raise ValueError("mutant anchor found %d times: %r" % (src.count(old), old[:60]))
    return src.replace(old, new)


def run_mutants(srcs):
    bad = 0
    base = check(**srcs)
    if base:
        print("FAIL: the unmutated source is already red: %s" % base)
        return 1
    for name, (key, old, new) in MUTANTS.items():
        try:
            m = dict(srcs)
            m[key] = mutate(srcs[key], old, new)
        except ValueError as e:
            print("FAIL: %s: %s" % (name, e))
            bad += 1
            continue
        if check(**m):
            print("caught: %s" % name)
        else:
            print("SURVIVED: %s" % name)
            bad += 1
    print("RESULT: %d mutant problem(s)" % bad)
    return 1 if bad else 0


GOOD_WIFI = """
static char gDefaultNameSuffix[6];
static volatile bool gDefaultNameSuffixKnown = false;
const char *wifi_manager_ReportedName(const char *name, char *buf, size_t bufLen) {
    if (name == NULL) { return ""; }
    if (strcmp(name, "DAQiFi") != 0) { return name; }
    char suffix[6];
    bool known;
    taskENTER_CRITICAL();
    known = gDefaultNameSuffixKnown;
    memcpy(suffix, gDefaultNameSuffix, sizeof(suffix));
    taskEXIT_CRITICAL();
    if (!known || buf == NULL) {
        return "";
    }
    return buf;
}
static void ApplyDefaultSuffixAndDeviceName(stateMachineInst_t *p) {
    taskENTER_CRITICAL();
    memcpy(gDefaultNameSuffix, macSuffix, sizeof(gDefaultNameSuffix));
    gDefaultNameSuffixKnown = true;
    taskEXIT_CRITICAL();
}
void wifi_manager_BootInit(void) {
    gDefaultNameSuffixKnown = false;
}
"""
GOOD_LAN = """
scpi_result_t SCPI_LANSsidGet(scpi_t * context) {
    return SCPI_LANStringGetImpl(context, wifi_manager_ReportedName(p->ssid, b, sizeof(b)));
}
scpi_result_t SCPI_LANHostnameGet(scpi_t * context) {
    const char *host = x ? wifi_manager_ReportedName(p->hostName, b, sizeof(b)) : D;
}
"""
GOOD_PB = """
switch (t) {
    case DaqifiOutMessage_ssid_tag:
        len += sizeof (out->ssid);
        break;
    case DaqifiOutMessage_host_name_tag:
        len += sizeof (out->host_name);
        break;
}
switch (t) {
    case DaqifiOutMessage_ssid_tag:
    {
        const char *s = wifi_manager_ReportedName(w->ssid, b, sizeof(b));
        memcpy(message.ssid, s, n);
        break;
    }
    case DaqifiOutMessage_host_name_tag:
    {
        const char *h = wifi_manager_ReportedName(w->hostName, b, sizeof(b));
        memcpy(message.host_name, h, n);
        break;
    }
    case DaqifiOutMessage_device_port_tag:
        break;
}
"""
GOOD_IFACE = """
static scpi_result_t SCPI_SysInfoTextGet(scpi_t * context) {
    snprintf(buffer, N, "  Mode: %s | SSID: %s\\r\\n", m,
        wifi_manager_ReportedName(pWifiSettings->ssid, b, sizeof(b)));
}
"""


def self_test():
    fails = 0
    good = dict(wifi=GOOD_WIFI, scpilan=GOOD_LAN, pbenc=GOOD_PB, iface=GOOD_IFACE)

    def expect(name, red, **over):
        nonlocal fails
        srcs = dict(good)
        for k, (a, b) in over.items():
            assert srcs[k].count(a) == 1, (name, a)
            srcs[k] = srcs[k].replace(a, b)
        got = bool(check(**srcs))
        ok = got == red
        print("%s: %s" % ("ok" if ok else "FAIL", name))
        if not ok:
            fails += 1

    expect("intact sources are green", False)
    expect("set dropped", True,
           wifi=("    gDefaultNameSuffixKnown = true;\n", ""))
    expect("BootInit clear dropped", True,
           wifi=("    gDefaultNameSuffixKnown = false;\n}", "}"))
    expect("a third writer (a clear where the WINC closes)", True,
           wifi=("void wifi_manager_BootInit(void) {",
                 "void Deinit(void) { gDefaultNameSuffixKnown = false; }\nvoid wifi_manager_BootInit(void) {"))
    expect("set before the suffix copy", True,
           wifi=("    memcpy(gDefaultNameSuffix, macSuffix, sizeof(gDefaultNameSuffix));\n    gDefaultNameSuffixKnown = true;",
                 "    gDefaultNameSuffixKnown = true;\n    memcpy(gDefaultNameSuffix, macSuffix, sizeof(gDefaultNameSuffix));"))
    expect("set outside the critical section", True,
           wifi=("    gDefaultNameSuffixKnown = true;\n    taskEXIT_CRITICAL();",
                 "    taskEXIT_CRITICAL();\n    gDefaultNameSuffixKnown = true;"))
    expect("reader copies the suffix outside the critical section", True,
           wifi=("    memcpy(suffix, gDefaultNameSuffix, sizeof(suffix));\n    taskEXIT_CRITICAL();",
                 "    taskEXIT_CRITICAL();\n    memcpy(suffix, gDefaultNameSuffix, sizeof(suffix));"))
    expect("unknown MAC returns the bare value", True,
           wifi=('    if (!known || buf == NULL) {\n        return "";',
                 '    if (!known || buf == NULL) {\n        return name;'))
    expect("helper no longer compares against DAQiFi", True,
           wifi=('strcmp(name, "DAQiFi")', 'strcmp(name, "DAQIFI")'))
    expect("the retired #1266 flag is back", True,
           wifi=("static char gDefaultNameSuffix[6];",
                 "static char gDefaultNameSuffix[6];\nstatic bool gDefaultSuffixApplied;"))
    expect("set only in a comment", True,
           wifi=("    gDefaultNameSuffixKnown = true;\n", "    // gDefaultNameSuffixKnown = true;\n"))
    expect("LAN:SSID? raw", True,
           scpilan=("wifi_manager_ReportedName(p->ssid, b, sizeof(b))", "p->ssid"))
    expect("LAN:HOST? raw", True,
           scpilan=("wifi_manager_ReportedName(p->hostName, b, sizeof(b))", "p->hostName"))
    expect("LAN:SSID? routes the HOST name instead", True,
           scpilan=("wifi_manager_ReportedName(p->ssid,", "wifi_manager_ReportedName(p->hostName,"))
    expect("PB ssid raw", True,
           pbenc=("wifi_manager_ReportedName(w->ssid, b, sizeof(b))", "w->ssid"))
    expect("PB host_name raw", True,
           pbenc=("wifi_manager_ReportedName(w->hostName, b, sizeof(b))", "w->hostName"))
    expect("PB ssid routed only in a comment", True,
           pbenc=("const char *s = wifi_manager_ReportedName(w->ssid, b, sizeof(b));",
                  "const char *s = w->ssid; /* wifi_manager_ReportedName(w->ssid) */"))
    expect("PB still uses the retired predicate", True,
           pbenc=("        break;\n    }\n    case DaqifiOutMessage_host_name_tag:",
                  "        x = wifi_manager_IsDefaultSsidSuffixPending(w->ssid);\n        break;\n    }\n    case DaqifiOutMessage_host_name_tag:"))
    expect("PB ssid writer case gone (only the size pass left)", True,
           pbenc=("        memcpy(message.ssid, s, n);\n", ""))
    expect("INFo? raw", True,
           iface=("wifi_manager_ReportedName(pWifiSettings->ssid, b, sizeof(b))", "pWifiSettings->ssid"))
    print("RESULT: %d self-test failure(s)" % fails)
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", help="wifi_manager.c")
    ap.add_argument("--scpilan")
    ap.add_argument("--pbenc")
    ap.add_argument("--iface")
    ap.add_argument("--mutants", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    if not (a.src and a.scpilan and a.pbenc and a.iface):
        ap.error("--src, --scpilan, --pbenc and --iface are required")
    srcs = {}
    for key, path in (("wifi", a.src), ("scpilan", a.scpilan),
                      ("pbenc", a.pbenc), ("iface", a.iface)):
        with open(path, encoding="utf-8", newline="") as f:
            srcs[key] = f.read()
    if a.mutants:
        return run_mutants(srcs)
    problems = check(**srcs)
    for p in problems:
        print("FAIL: %s" % p)
    print("RESULT: %d problem(s)" % len(problems))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
