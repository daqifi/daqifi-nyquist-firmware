#!/usr/bin/env python3
"""#1712: a stream arm refuses while SD:BENCHmark runs.

A START, THRoughput or WIFI:FINd? armed from the other transport while a
benchmark runs tears down the benchmark's SD write and can put its chunks into
the session's recording. The fix is a front-door refusal (-221) plus the same
check inside each arm's IsEnabled publish section, for a benchmark that claims
in between. This pins, comments stripped:

  A  SD_BenchmarkInProgress() (SCPIStorageSD.c) returns
     gSDBenchmarkResults.testInProgress -- the benchmark's own claim;
  F  SCPI_RefuseSessionStartIfSdBench (SCPIInterface.c) reads
     SD_BenchmarkInProgress() and pushes SCPI_ERROR_SETTINGS_CONFLICT;
  W  it is called in SCPI_RunSessionStartClaimed (THRoughput and WIFI:FINd)
     before `body(`, and in SCPI_StartStreaming before
     `SCPI_StartStreamingClaimed(`;
  C  in each of SCPI_RunThroughputBenchClaimed, FindMeasureStep and
     SCPI_StartStreamingClaimed, the critical section that stores
     `IsEnabled = true` also reads `sdBenchBusy = SD_BenchmarkInProgress();`,
     and the `if (` that guards that store requires `!sdBenchBusy`.

--self-test applies one mutant per rule to the real sources and requires each
to fail, and requires the unmutated sources to pass.
"""
import re
import sys

SCPI = '../../firmware/src/services/SCPI/SCPIInterface.c'
SD = '../../firmware/src/services/SCPI/SCPIStorageSD.c'

ARMS = {
    'SCPI_RunThroughputBenchClaimed': 'pStreamCfg->IsEnabled = true;',
    'FindMeasureStep': 'cfg->IsEnabled = true;',
    'SCPI_StartStreamingClaimed': 'pRunTimeStreamConfig->IsEnabled = true;',
}


def strip(src):
    src = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), src, flags=re.S)
    return re.sub(r'//[^\n]*', '', src)


def body(src, name):
    """The function `name` defined at column 0, by balanced braces, or None."""
    m = re.search(r'^[A-Za-z_][^\n;]*\b' + re.escape(name) + r'\(', src, re.M)
    if not m:
        return None
    i = src.find('{', m.end())
    if i < 0:
        return None
    depth = 0
    for j in range(i, len(src)):
        if src[j] == '{':
            depth += 1
        elif src[j] == '}':
            depth -= 1
            if depth == 0:
                return src[i:j + 1]
    return None


def check(scpi_src, sd_src):
    scpi, sd = strip(scpi_src), strip(sd_src)
    errs = []

    acc = body(sd, 'SD_BenchmarkInProgress')
    if acc is None or not re.search(r'return\s+gSDBenchmarkResults\.testInProgress\s*;', acc):
        errs.append('A: SD_BenchmarkInProgress() does not return the benchmark claim')

    fd = body(scpi, 'SCPI_RefuseSessionStartIfSdBench')
    if fd is None or 'SD_BenchmarkInProgress()' not in fd \
            or 'SCPI_ERROR_SETTINGS_CONFLICT' not in fd:
        errs.append('F: the front-door helper does not read the claim and push -221')

    for fn, call in (('SCPI_RunSessionStartClaimed', 'body('),
                     ('SCPI_StartStreaming', 'SCPI_StartStreamingClaimed(')):
        b = body(scpi, fn)
        ref = b.find('SCPI_RefuseSessionStartIfSdBench(') if b else -1
        arm = b.find(call) if b else -1
        if ref < 0 or arm < 0 or ref > arm:
            errs.append(f'W: {fn} does not refuse on the benchmark before {call}')

    for fn, store in ARMS.items():
        b = body(scpi, fn)
        k = b.find(store) if b else -1
        if k < 0:
            errs.append(f'C: {fn}: publish store {store!r} not found')
            continue
        enter = b.rfind('taskENTER_CRITICAL();', 0, k)
        exit_ = b.find('taskEXIT_CRITICAL();', k)
        section = b[enter:exit_] if enter >= 0 and exit_ >= 0 else ''
        if b.find('taskEXIT_CRITICAL();', enter, k) >= 0:
            section = ''          # the store is not inside that section
        if not re.search(r'sdBenchBusy\s*=\s*SD_BenchmarkInProgress\(\)\s*;', section):
            errs.append(f'C: {fn}: the claim is not read inside the publish section')
        guard = section.rfind('if (', 0, section.find(store)) if section else -1
        cond = section[guard:section.find('{', guard)] if guard >= 0 else ''
        if '!sdBenchBusy' not in cond:
            errs.append(f'C: {fn}: the publish is not guarded by !sdBenchBusy')
    return errs


def self_test():
    scpi = open(SCPI, encoding='utf-8', errors='replace', newline='').read()
    sd = open(SD, encoding='utf-8', errors='replace', newline='').read()
    fails = 0
    base = check(scpi, sd)
    print(f"  {'ok  ' if not base else 'FAIL'} the unmutated sources pass {base or ''}")
    fails += bool(base)

    def mut(name, s_scpi, s_sd, expect):
        nonlocal fails
        errs = check(s_scpi, s_sd)
        killed = any(e.startswith(expect) for e in errs)
        print(f"  {'ok  ' if killed else 'FAIL'} mutant {name} -> {expect}")
        fails += not killed

    def once(src, old, new):
        assert src.count(old) == 1, old
        return src.replace(old, new)

    mut('accessor_returns_false',
        scpi, once(sd, 'return gSDBenchmarkResults.testInProgress;', 'return false;'), 'A')
    fdb = body(scpi, 'SCPI_RefuseSessionStartIfSdBench')
    fdk = scpi.find(fdb)
    mut('front_door_pushes_200',
        scpi[:fdk] + once(fdb, 'SCPI_ERROR_SETTINGS_CONFLICT', 'SCPI_ERROR_EXECUTION_ERROR')
        + scpi[fdk + len(fdb):], sd, 'F')
    mut('thr_finder_front_door_gone', once(scpi,
        '    if (SCPI_RefuseSessionStartIfIperf(context, what) ||\r\n'
        '        SCPI_RefuseSessionStartIfSdBench(context, what)) {',
        '    if (SCPI_RefuseSessionStartIfIperf(context, what)) {'), sd, 'W')
    mut('start_front_door_gone', once(scpi,
        ' ||\r\n        SCPI_RefuseSessionStartIfSdBench(context, "SYSTem:STReam:START")) {',
        ') {'), sd, 'W')
    for fn in ARMS:
        b = body(scpi, fn)
        k = scpi.find(b)
        read = '    sdBenchBusy = SD_BenchmarkInProgress();\r\n'
        moved = b.replace(read, '').replace('    taskENTER_CRITICAL();\r\n',
                                             read + '    taskENTER_CRITICAL();\r\n', 1)
        mut(f'{fn}_read_outside_section', scpi[:k] + moved + scpi[k + len(b):], sd, 'C')
        unguarded = re.sub(r' && !sdBenchBusy\)', ')', b, count=1)
        if unguarded == b:
            unguarded = re.sub(r' &&\r\n\s*!sdBenchBusy', '', b, count=1)
        if unguarded == b:
            unguarded = b.replace('!sdBenchBusy', 'true', 1)
        mut(f'{fn}_publish_unguarded', scpi[:k] + unguarded + scpi[k + len(b):], sd, 'C')
    print(f"self-test: {'PASS' if not fails else f'{fails} FAILED'}")
    return 1 if fails else 0


def main():
    if '--self-test' in sys.argv[1:]:
        return self_test()
    errs = check(open(SCPI, encoding='utf-8', errors='replace', newline='').read(),
                 open(SD, encoding='utf-8', errors='replace', newline='').read())
    for e in errs:
        print('ERROR: #1712 ' + e)
    if not errs:
        print('OK: #1712 benchmark refusal pinned at all three arms (front door + publish section)')
    return 1 if errs else 0


if __name__ == '__main__':
    sys.exit(main())
