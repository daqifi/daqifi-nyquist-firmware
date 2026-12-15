#!/usr/bin/env python3
"""#1504 wiring pins: BENCHmark 2's forced test pattern.

test_1504_bench_forced_pattern.c compiles the REAL test-mode block of
streaming.c and checks the rule: a pattern pipeline mode forced is cleared
when the mode leaves pipeline, an explicit one never is, and a save/restore
round trip keeps whichever it was. What a host test cannot see is whether the
FIRMWARE uses that block the way the test assumes. This reads the real
source, comments stripped, and pins:

  W1  no SCPIInterface.c path restores the benchmark mode or the pattern
      through the two setters from a saved variable: restoring that way turns
      a forced pattern into an explicit one, and the next BENCH 0 leaves it
      on -- the defect by another road. The setters are called only with a
      literal, a BENCHMARK_* level, or the SCPI callbacks' own parsed value;
  W2  exactly the two functions that save the test mode do so (the
      throughput benchmark and the WiFi finder), and each restores it on
      every exit path it has today: the benchmark 3 times (buffer prepare
      failure, refused arm, the end), the finder 2 (buffer prepare failure,
      the end). A text count cannot follow paths, so a NEW exit after the
      save fails this pin until the count is raised -- on purpose: whoever
      adds the exit is made to look at whether it restores;
  W3  Streaming_Init clears gTestPatternForced at boot, alongside the pattern;
  W4  the six test-mode functions are defined INSIDE the spliced block, so
      the host test compiles the code that ships, and the block's markers
      each appear exactly once;
  W5  the host test's copy of StreamingTestMode has the same fields, in the
      same order and with the same types, as streaming.h's.
"""
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE.parents[1] / 'firmware' / 'src'
FILES = {
    'scpi': SRC / 'services' / 'SCPI' / 'SCPIInterface.c',
    'str': SRC / 'services' / 'streaming.c',
    'hdr': SRC / 'services' / 'streaming.h',
    'test': HERE / 'test_1504_bench_forced_pattern.c',
}
BEGIN = '/* #1504 TEST-MODE BLOCK BEGIN.'
END = '/* #1504 TEST-MODE BLOCK END */'
BLOCK_FUNCS = ('Streaming_SetTestPattern', 'Streaming_GetTestPattern',
               'Streaming_SetBenchmarkMode', 'Streaming_GetBenchmarkMode',
               'Streaming_TestModeSave', 'Streaming_TestModeRestore')
RESTORES = {'SCPI_RunThroughputBenchClaimed': 3, 'SCPI_WifiFindRateClaimed': 2}
SETTER_ARG_OK = re.compile(r'^(?:\d+u?|BENCHMARK_[A-Z]+|\(uint32_t\)\s*(?:val|pattern))$')


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)),
                  text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def functions(text):
    """-> [(name, body)] for every top-level function definition."""
    out = []
    for m in re.finditer(r'^[A-Za-z_][\w \*]*?\b(\w+)\s*\([^;{]*\)\s*\{', text, re.M):
        j = m.end() - 1
        depth = 0
        for k in range(j, len(text)):
            if text[k] == '{':
                depth += 1
            elif text[k] == '}':
                depth -= 1
                if depth == 0:
                    out.append((m.group(1), text[j:k + 1]))
                    break
    return out


def struct_fields(text):
    m = re.search(r'typedef struct \{([^}]*)\}\s*StreamingTestMode;', text)
    if not m:
        return None
    return [re.sub(r'\s+', ' ', f).strip() for f in m.group(1).split(';') if f.strip()]


def problems(src):
    t = {k: strip_comments(v.replace('\r\n', '\n')) for k, v in src.items()}
    out = []

    # W1
    for fn in ('Streaming_SetBenchmarkMode', 'Streaming_SetTestPattern'):
        for m in re.finditer(fn + r'\(([^)]*\)?)\);', t['scpi']):
            arg = m.group(1).strip()
            if not SETTER_ARG_OK.match(arg):
                out.append('W1: %s(%s) in SCPIInterface.c -- a restore must use '
                           'Streaming_TestModeRestore' % (fn, arg))

    # W2
    savers = {n: b.count('Streaming_TestModeRestore(')
              for n, b in functions(t['scpi']) if 'Streaming_TestModeSave(' in b}
    if set(savers) != set(RESTORES):
        out.append('W2: the functions saving the test mode are %r, expected %r'
                   % (sorted(savers), sorted(RESTORES)))
    for name, want in RESTORES.items():
        if name in savers and savers[name] != want:
            out.append('W2: %s restores the test mode %d time(s), expected %d'
                       % (name, savers[name], want))

    # W3
    init = dict(functions(t['str'])).get('Streaming_Init', '')
    if not re.search(r'\bgTestPatternForced\s*=\s*0u?\s*;', init):
        out.append('W3: Streaming_Init must clear gTestPatternForced')

    # W4
    raw = src['str'].replace('\r\n', '\n')
    if raw.count(BEGIN) != 1 or raw.count(END) != 1:
        out.append('W4: the test-mode block markers must each appear once '
                   '(BEGIN %d, END %d)' % (raw.count(BEGIN), raw.count(END)))
    else:
        inside = strip_comments(raw[raw.index(BEGIN):raw.index(END)])
        outside = strip_comments(raw[:raw.index(BEGIN)] + raw[raw.index(END):])
        names_in = {n for n, _ in functions(inside)}
        names_out = {n for n, _ in functions(outside)}
        for fn in BLOCK_FUNCS:
            if fn not in names_in:
                out.append('W4: %s is not defined inside the spliced block' % fn)
            if fn in names_out:
                out.append('W4: %s is defined outside the spliced block' % fn)

    # W5
    h, c = struct_fields(t['hdr']), struct_fields(t['test'])
    if h is None or h != c:
        out.append('W5: StreamingTestMode differs: streaming.h %r, test %r' % (h, c))
    return out


def _real():
    return {k: p.read_text(encoding='utf-8', errors='replace') for k, p in FILES.items()}


MUTANTS = [
    ('W1 a sweep restores through the setters again', 'scpi',
     '    Streaming_TestModeRestore(&savedTestMode);\n    StreamFreq_Set(pStreamCfg, savedFrequency);\n    pStreamCfg->ClockPeriod = savedClockPeriod;\n    Streaming_RestoreRateConfigured',
     '    Streaming_SetBenchmarkMode(savedTestMode.benchmarkMode);\n    Streaming_SetTestPattern(savedTestMode.testPattern);\n    StreamFreq_Set(pStreamCfg, savedFrequency);\n    pStreamCfg->ClockPeriod = savedClockPeriod;\n    Streaming_RestoreRateConfigured'),
    ('W2 the WiFi finder drops its final restore', 'scpi',
     '    Streaming_TestModeRestore(&savedTestMode);\n    StreamFreq_Set(cfg, savedFrequency);',
     '    StreamFreq_Set(cfg, savedFrequency);'),
    ('W2 a third save site appears', 'scpi',
     'static scpi_result_t SCPI_GetTestPattern(scpi_t * context) {\n',
     'static scpi_result_t SCPI_GetTestPattern(scpi_t * context) {\n    StreamingTestMode x; Streaming_TestModeSave(&x); Streaming_TestModeRestore(&x);\n'),
    ('W3 boot no longer clears the flag', 'str',
     '    gTestPatternForced = 0;    // #1504: boot never inherits a forced pattern\n', ''),
    ('W4 BENCH setter moved out of the block', 'str',
     '/* #1504 TEST-MODE BLOCK END */\n', '/* #1504 TEST-MODE BLOCK END */\nvoid Streaming_SetBenchmarkMode(uint32_t mode) { gBenchmarkMode = mode; }\n'),
    ('W4 END marker duplicated', 'str',
     '/* #1504 TEST-MODE BLOCK END */\n', '/* #1504 TEST-MODE BLOCK END */\n/* #1504 TEST-MODE BLOCK END */\n'),
    ('W5 header struct gains a field', 'hdr',
     '    bool     patternForced;\n} StreamingTestMode;',
     '    bool     patternForced;\n    uint32_t extra;\n} StreamingTestMode;'),
]


def self_test():
    real = _real()
    base = problems(real)
    rows = [('the real source passes', base == [], base)]
    for label, which, a, b in MUTANTS:
        src = dict(real)
        text = src[which].replace('\r\n', '\n')
        if text.count(a) != 1:
            rows.append(('mutant anchor present: ' + label, False, text.count(a)))
            continue
        src[which] = text.replace(a, b)
        got = problems(src)
        rows.append(('mutant caught: ' + label, bool(got), got[:1]))
    bad = 0
    for label, ok, got in rows:
        bad += not ok
        print('%-4s %-54s -> %r' % ('ok' if ok else 'FAIL', label, got))
    return bad


def main():
    if '--self-test' in sys.argv[1:]:
        sys.exit(1 if self_test() else 0)
    probs = problems(_real())
    for p in probs:
        print('#1504: ' + p)
    if probs:
        sys.exit(1)
    print('#1504: forced-pattern test mode wired (W1-W5)')


if __name__ == '__main__':
    main()
