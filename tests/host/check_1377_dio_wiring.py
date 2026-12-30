#!/usr/bin/env python3
"""#1377 (DIO half): the SD header's digital_port_logged comes from the session.

test_1377_sd_header_digital_port.c proves the encoder writes tag 77 (true and
false, both on the wire). This pins the WIRING it cannot reach, because
streaming.c is not host-compilable. All checks run on comment-stripped text
(cc -fpreprocessed -E, line markers dropped), so prose cannot satisfy or trip
them, and each is scoped to the body of the function it is about.

streaming.c:
  (a) Streaming_BuildChannelMapping freezes the flag: it reads
      `BoardRunTimeConfig_Get(BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE)` and stores
      it with `gChannelMappingDio = *<that pointer>;`, and nothing else in the
      file assigns gChannelMappingDio. Every mapping build runs under the
      session-start claim, which (#977), like a running session, refuses
      DIO:PORt:ENAble, so the frozen value is the one the session's set
      layout (Streaming_SessionLogsDio, #1570) uses for the whole session.
  (b) Streaming_GetChannelMappingDio returns gChannelMappingDio.
  (c) Streaming_BuildSdFileHeader sets `.digitalPortLogged =
      Streaming_DioInSet()` exactly once (the session's frozen layout, #1570), passes that session to
      Nanopb_EncodeSdHeader, and does NOT read the live config
      (DIOGlobalEnable / BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE).
  (f) Streaming_SessionLogsDio returns exactly
      `Streaming_GetChannelMappingDio() && (gBenchmarkMode != BENCHMARK_PIPELINE)`
      -- the frozen enable, and not a PIPELINE benchmark (audit r1: that mode
      never samples DIO) -- and reads no live DIO config.
  (g) The coupling (f) depends on (#1570): the port is sampled INTO the set
      only under `if (Streaming_DioInSet()) {` (that block calls
      DIO_StreamingSample and writes AInSample_DioSlot, and nothing else in the
      file writes the slot); the only other DIO_StreamingSample call is inside
      the block of `if (gBenchmarkMode != BENCHMARK_PIPELINE) {`; and in
      SCPIInterface.c every Streaming_SetDioInSet call passes a variable that
      was assigned `Streaming_SessionLogsDio()`. So the header's flag and the
      set layout are one frozen value.
  (The #1570 audit's encoder wake on a pool-exhausted tick is pinned by
   check_1651_dropped_tick_triggers.py, rule 6: once #1651 sent that tick
   through the trigger block, the wake became the loop's own, given on every
   tick.)
  (d) fields_sd_metadata lists DaqifiOutMessage_digital_port_logged_tag, and
      its .Size equals the number of tags it lists (a tag past .Size is never
      encoded).

NanoPB_Encoder.c:
  (e) Nanopb_EncodeImpl's switch has
      `case DaqifiOutMessage_digital_port_logged_tag:
           encode_digital_port_logged(&message, pSession); break;`.

Usage: check_1377_dio_wiring.py [--self-test]
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
STREAMING = os.path.join(HERE, '../../firmware/src/services/streaming.c')
ENCODER = os.path.join(HERE, '../../firmware/src/services/DaqifiPB/NanoPB_Encoder.c')
SCPI = os.path.join(HERE, '../../firmware/src/services/SCPI/SCPIInterface.c')


def strip_comments(text):
    r = subprocess.run(['cc', '-fpreprocessed', '-E', '-x', 'c', '-'],
                       input=text, capture_output=True, text=True)
    if r.returncode != 0 or not r.stdout.strip():
        sys.exit('check_1377_dio_wiring: could not preprocess the source')
    return re.sub(r'^#.*$', '', r.stdout, flags=re.M)


def body_of(src, head_re):
    """Brace-matched body of the first DEFINITION matching head_re, or None."""
    m = re.search(head_re + r'[^;{]*\{', src)
    if not m:
        return None
    depth, i = 1, m.end()
    while i < len(src) and depth:
        if src[i] == '{':
            depth += 1
        elif src[i] == '}':
            depth -= 1
        i += 1
    return src[m.end():i - 1] if depth == 0 else None


def check_streaming(src):
    fails = []
    build = body_of(src, r'\buint8_t\s+Streaming_BuildChannelMapping\s*\(')
    if build is None:
        fails.append('(a) Streaming_BuildChannelMapping definition not found '
                     '(NOT EVALUATED)')
    else:
        ptr = re.search(r'(\w+)\s*=\s*BoardRunTimeConfig_Get\s*\(\s*'
                        r'BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE\s*\)\s*;', build)
        if not ptr:
            fails.append('(a) Streaming_BuildChannelMapping does not read '
                         'BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE')
        elif len(re.findall(r'\bgChannelMappingDio\s*=\s*\*\s*' + ptr.group(1)
                            + r'\s*;', build)) != 1:
            fails.append('(a) Streaming_BuildChannelMapping does not store '
                         f'`gChannelMappingDio = *{ptr.group(1)};` exactly once')
    writes = re.findall(r'\bgChannelMappingDio\s*=(?!=)', src)
    decl = re.findall(r'\bstatic\s+(?:volatile\s+)?bool\s+gChannelMappingDio\s*=',
                      src)
    if len(writes) - len(decl) != 1:
        fails.append(f'(a) gChannelMappingDio is assigned {len(writes) - len(decl)}x '
                     'outside its declaration, expected 1 (the mapping build)')

    get = body_of(src, r'\bbool\s+Streaming_GetChannelMappingDio\s*\(\s*void\s*\)')
    if get is None:
        fails.append('(b) Streaming_GetChannelMappingDio definition not found '
                     '(NOT EVALUATED)')
    elif not re.fullmatch(r'\s*return\s+gChannelMappingDio\s*;\s*', get):
        fails.append('(b) Streaming_GetChannelMappingDio does not just return '
                     'gChannelMappingDio')

    hdr = body_of(src, r'\bstatic\s+void\s+Streaming_BuildSdFileHeader\s*\(')
    if hdr is None:
        fails.append('(c) Streaming_BuildSdFileHeader definition not found '
                     '(NOT EVALUATED)')
    else:
        sets = re.findall(r'\.digitalPortLogged\s*=\s*([^,}]+)', hdr)
        if [x.strip() for x in sets] != ['Streaming_DioInSet()']:
            fails.append('(c) the header session sets .digitalPortLogged from '
                         f'{[x.strip() for x in sets]}, expected exactly '
                         "['Streaming_DioInSet()'] -- the session's frozen "
                         'layout, not a recomputation or the live config')
        if re.search(r'DIOGlobalEnable|BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE', hdr):
            fails.append('(c) Streaming_BuildSdFileHeader reads the LIVE DIO '
                         'config -- the header must describe the session started')
        if not re.search(r'Nanopb_EncodeSdHeader\s*\(\s*\w+\s*,\s*'
                         r'&fields_sd_metadata\s*,\s*&session\s*,', hdr):
            fails.append('(c) Streaming_BuildSdFileHeader does not pass '
                         '&fields_sd_metadata and &session to Nanopb_EncodeSdHeader')

    logs = body_of(src, r'\b(?:static\s+)?bool\s+Streaming_SessionLogsDio\s*\(\s*void\s*\)')
    if logs is None:
        fails.append('(f) Streaming_SessionLogsDio definition not found '
                     '(NOT EVALUATED)')
    elif not re.fullmatch(r'\s*return\s+Streaming_GetChannelMappingDio\s*\(\s*\)'
                          r'\s*&&\s*\(\s*gBenchmarkMode\s*!=\s*BENCHMARK_PIPELINE'
                          r'\s*\)\s*;\s*', logs):
        fails.append('(f) Streaming_SessionLogsDio is not exactly `return '
                     'Streaming_GetChannelMappingDio() && (gBenchmarkMode != '
                     'BENCHMARK_PIPELINE);` -- a PIPELINE session never samples '
                     'DIO, so the header must say false there')

    def block_end(src, opened):
        depth, i = 1, opened
        while i < len(src) and depth:
            depth += {'{': 1, '}': -1}.get(src[i], 0)
            i += 1
        return i

    calls = [mm.start() for mm in re.finditer(r'\bDIO_StreamingSample\s*\(', src)]
    slots = [mm.start() for mm in re.finditer(r'\*\s*AInSample_DioSlot\s*\([^;]*\)\s*=(?!=)', src)]
    inset = [mm for mm in re.finditer(r'if\s*\(\s*Streaming_DioInSet\s*\(\s*\)\s*\)\s*\{', src)]
    gate = re.search(r'if\s*\(\s*gBenchmarkMode\s*!=\s*BENCHMARK_PIPELINE\s*\)\s*\{',
                     src)
    def inside(pos, mm):
        return mm.end() <= pos < block_end(src, mm.end())
    if len(calls) != 2:
        fails.append(f'(g) DIO_StreamingSample is called {len(calls)}x in '
                     'streaming.c, expected 2 (into the set, and the fallback)')
    elif len(slots) != 1:
        fails.append(f'(g) the set\'s digital slot is written {len(slots)}x, '
                     'expected 1')
    elif not gate:
        fails.append('(g) the `if (gBenchmarkMode != BENCHMARK_PIPELINE) {` '
                     'block is gone -- Streaming_SessionLogsDio no longer '
                     'mirrors when DIO is sampled')
    else:
        setblk = [mm for mm in inset if inside(slots[0], mm)]
        if not setblk:
            fails.append('(g) the digital slot is written outside an `if '
                         '(Streaming_DioInSet()) {` block -- a set without '
                         'the slot would be written past its values')
        else:
            first = [c for c in calls if inside(c, setblk[0])]
            rest = [c for c in calls if not inside(c, setblk[0])]
            if len(first) != 1 or len(rest) != 1:
                fails.append('(g) exactly one DIO_StreamingSample must be in '
                             'the Streaming_DioInSet() block that writes the '
                             f'slot (found {len(first)})')
            elif not inside(rest[0], gate):
                fails.append('(g) the fallback DIO_StreamingSample is outside '
                             'the `if (gBenchmarkMode != BENCHMARK_PIPELINE)` '
                             'block -- Streaming_SessionLogsDio would say false '
                             'for a PIPELINE session that DOES sample DIO')

    m = re.search(r'NanopbFlagsArray\s+fields_sd_metadata\s*=\s*\{\s*'
                  r'\.Size\s*=\s*(\d+)\s*,\s*\.Data\s*=\s*\{([^}]*)\}', src)
    if not m:
        fails.append('(d) fields_sd_metadata not found (NOT EVALUATED)')
    else:
        tags = [t for t in re.split(r'[\s,]+', m.group(2)) if t]
        if 'DaqifiOutMessage_digital_port_logged_tag' not in tags:
            fails.append('(d) fields_sd_metadata does not list '
                         'DaqifiOutMessage_digital_port_logged_tag')
        if int(m.group(1)) != len(tags):
            fails.append(f'(d) fields_sd_metadata .Size is {m.group(1)} but it '
                         f'lists {len(tags)} tags -- the ones past .Size are '
                         'never encoded')
    return fails


def check_encoder(src):
    impl = body_of(src, r'\bstatic\s+size_t\s+Nanopb_EncodeImpl\s*\([^;{]*'
                        r'pSession[^;{]*\)')
    if impl is None:
        return ['(e) Nanopb_EncodeImpl definition (taking pSession) not found '
                '(NOT EVALUATED)']
    n = len(re.findall(r'case\s+DaqifiOutMessage_digital_port_logged_tag\s*:\s*'
                       r'encode_digital_port_logged\s*\(\s*&message\s*,\s*'
                       r'pSession\s*\)\s*;\s*break\s*;', impl))
    if n != 1:
        return [f'(e) the digital_port_logged case calling '
                f'encode_digital_port_logged(&message, pSession) found {n}x, '
                'expected 1']
    return []


def check_scpi(src):
    sets = re.findall(r'\bStreaming_SetDioInSet\s*\(\s*(\w+)\s*\)\s*;', src)
    if not sets:
        return ['(g) no Streaming_SetDioInSet call in SCPIInterface.c '
                '(NOT EVALUATED)']
    fails = []
    for v in set(sets):
        srcs = re.findall(r'\b' + v + r'\s*=\s*([^;]+);', src)
        if not srcs or any(x.strip() != 'Streaming_SessionLogsDio()' for x in srcs):
            fails.append(f'(g) Streaming_SetDioInSet({v}) takes a value '
                         f'assigned from {[x.strip() for x in srcs]}, expected '
                         "only ['Streaming_SessionLogsDio()']")
    # (i) #1570 audit: every start path that freezes the layout re-checks it
    # at arm and refuses -- a SYST:STR:BENCH change in the pre-arm window
    # would otherwise arm a DIO-enabled session with no digital slot.
    moved = len(re.findall(r'\bStreaming_DioLayoutMoved\s*\(\s*\)', src))
    if moved != len(sets):
        fails.append(f'(i) {len(sets)} start path(s) freeze the DIO layout but '
                     f'{moved} re-check it at arm (Streaming_DioLayoutMoved)')
    for m in re.finditer(r'\bStreaming_DioLayoutMoved\s*\(\s*\)', src):
        ctx = src[:m.start()]
        # the call's own statement or condition: back to the last ; { or }
        stmt = ctx[max(ctx.rfind(';'), ctx.rfind('{'), ctx.rfind('}')) + 1:]
        if not re.search(r'\bmappingMoved\s*=(?!=)|\bmappingSelNow\s*!=\s*'
                         r'mappingSelAtBuild\s*\|\|', stmt):
            fails.append('(i) a Streaming_DioLayoutMoved() call is not part '
                         'of a mappingMoved refusal')
    return fails


def checks(stream_raw, enc_raw, scpi_raw):
    return (check_streaming(strip_comments(stream_raw))
            + check_encoder(strip_comments(enc_raw))
            + check_scpi(strip_comments(scpi_raw)))


S_MUTANTS = [
    ('the header reads the LIVE config instead of the frozen mapping',
     '                .digitalPortLogged = Streaming_DioInSet(),\n',
     '                .digitalPortLogged = *(bool*)BoardRunTimeConfig_Get(\n'
     '                        BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE),\n'),
    ('the header always says true',
     '                .digitalPortLogged = Streaming_DioInSet(),\n',
     '                .digitalPortLogged = true,\n'),
    ('the header recomputes the predicate instead of reading the frozen layout',
     '                .digitalPortLogged = Streaming_DioInSet(),\n',
     '                .digitalPortLogged = Streaming_SessionLogsDio(),\n'),
    ('the header skips the session-mode term (audit r1 defect)',
     '                .digitalPortLogged = Streaming_DioInSet(),\n',
     '                .digitalPortLogged = Streaming_GetChannelMappingDio(),\n'),
    ('the PIPELINE term is dropped',
     '    return Streaming_GetChannelMappingDio() &&\n'
     '           (gBenchmarkMode != BENCHMARK_PIPELINE);\n',
     '    return Streaming_GetChannelMappingDio();\n'),
    ('the PIPELINE term is inverted',
     '           (gBenchmarkMode != BENCHMARK_PIPELINE);\n',
     '           (gBenchmarkMode == BENCHMARK_PIPELINE);\n'),
    ('the fallback DIO_StreamingSample leaves the PIPELINE skip block',
     '                if (!dioSampled && !tickDropped) {\n'
     '                    DIO_StreamingSample(&pBoardData->DIOLatest);\n'
     '                }\n'
     '                DioProbe_PulseEnd(4);\n            }\n',
     '                DioProbe_PulseEnd(4);\n            }\n'
     '            if (!dioSampled && !tickDropped) {\n'
     '                DIO_StreamingSample(&pBoardData->DIOLatest);\n'
     '            }\n'),
    ('the slot is written whatever the session layout',
     '            if (Streaming_DioInSet()) {\n'
     '                DIO_StreamingSample(&pBoardData->DIOLatest);\n'
     '                dioSampled = true;\n'
     '                *AInSample_DioSlot(pPublicSampleList) = AInSample_PackDio(\n'
     '                        pBoardData->DIOLatest.Mask, pBoardData->DIOLatest.Values);\n'
     '            }\n',
     '            DIO_StreamingSample(&pBoardData->DIOLatest);\n'
     '            dioSampled = true;\n'
     '            *AInSample_DioSlot(pPublicSampleList) = AInSample_PackDio(\n'
     '                    pBoardData->DIOLatest.Mask, pBoardData->DIOLatest.Values);\n'),
    ('the mapping build never freezes the flag',
     '    gChannelMappingDio = *pDioGlobalEnable;\n', ''),
    ('the mapping build freezes a constant',
     '    gChannelMappingDio = *pDioGlobalEnable;\n',
     '    gChannelMappingDio = true;\n'),
    ('the getter returns a constant',
     '    return gChannelMappingDio;', '    return true;'),
    ('the tag is dropped from the header field list',
     '        DaqifiOutMessage_digital_port_logged_tag,\n', ''),
    ('.Size is not bumped, so tag 77 is never encoded',
     '    .Size = 8,\n', '    .Size = 7,\n'),
]
C_MUTANTS = [
    ('START arms without re-checking the DIO layout',
     '    } else if (mappingSelNow != mappingSelAtBuild ||\n'
     '               Streaming_DioLayoutMoved()) {\n',
     '    } else if (mappingSelNow != mappingSelAtBuild) {\n'),
    ('the throughput bench arms without re-checking the DIO layout',
     '                        != mappingSelAtBuild) || Streaming_DioLayoutMoved();\n',
     '                        != mappingSelAtBuild);\n'),
    ('the rate finder arms without re-checking the DIO layout',
     '        mappingMoved = (selNow != basis->mappingSelAtBuild) ||\n'
     '                       Streaming_DioLayoutMoved();\n',
     '        mappingMoved = (selNow != basis->mappingSelAtBuild);\n'),
    ('the re-check is computed but not used in the refusal',
     '        mappingMoved = (selNow != basis->mappingSelAtBuild) ||\n'
     '                       Streaming_DioLayoutMoved();\n',
     '        mappingMoved = (selNow != basis->mappingSelAtBuild);\n'
     '        (void)Streaming_DioLayoutMoved();\n'),
    ('a start path sizes the sets from the live enable',
     '        const bool dioInSet = Streaming_SessionLogsDio();   /* #1570 */\n'
     '        MemoryConfig* mc = ',
     '        const bool dioInSet = *(bool*)BoardRunTimeConfig_Get(\n'
     '                BOARDRUNTIMECONFIG_DIO_GLOBAL_ENABLE);\n'
     '        MemoryConfig* mc = '),
    ('a start path sets the flag from a constant',
     '        Streaming_SetDioInSet(dioInSet);\n\n',
     '        Streaming_SetDioInSet(true);\n\n'),
]
E_MUTANTS = [
    ('the encoder case is dropped',
     '            case DaqifiOutMessage_digital_port_logged_tag:\n'
     '                encode_digital_port_logged(&message, pSession);\n'
     '                break;\n', ''),
    ('the encoder passes no session',
     '                encode_digital_port_logged(&message, pSession);\n',
     '                encode_digital_port_logged(&message, NULL);\n'),
]


def read(path):
    with open(path, encoding='utf-8') as f:
        return f.read().replace('\r\n', '\n')


def main():
    s_raw, e_raw, c_raw = read(STREAMING), read(ENCODER), read(SCPI)
    if sys.argv[1:] == ['--self-test']:
        base = checks(s_raw, e_raw, c_raw)
        if base:
            print('SELF-TEST: the unmutated source already fails:', *base,
                  sep='\n  ')
            return 1
        bad = 0
        for which, muts in (('s', S_MUTANTS), ('e', E_MUTANTS),
                            ('c', C_MUTANTS)):
            raw = {'s': s_raw, 'e': e_raw, 'c': c_raw}[which]
            for name, old, new in muts:
                if raw.count(old) != 1:
                    print(f'SELF-TEST: mutant "{name}": anchor found '
                          f'{raw.count(old)}x, expected 1 -- source drifted')
                    bad += 1
                    continue
                mut = raw.replace(old, new)
                got = checks(*(mut if w == which else r for w, r in
                               (('s', s_raw), ('e', e_raw), ('c', c_raw))))
                if not got:
                    print(f'SELF-TEST: mutant "{name}" SURVIVED')
                    bad += 1
        total = len(S_MUTANTS) + len(E_MUTANTS) + len(C_MUTANTS)
        print(f'check_1377_dio_wiring self-test: {total - bad}/{total} '
              'mutants killed')
        return 1 if bad else 0
    if sys.argv[1:]:
        print(__doc__)
        return 2
    fails = checks(s_raw, e_raw, c_raw)
    for f in fails:
        print('ERROR: #1377 --', f)
    if not fails:
        print('check_1377_dio_wiring: OK (8 wiring checks)')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
