#!/usr/bin/env python3
"""#1748: the byte-bound transport cap term is scaled for the voltage precision.

test_1748_precision_cap.c pins the arithmetic in StreamingPrecisionCap.h. This
pins the other half: that Streaming_ComputeMaxFreqTermsForConfigIface USES it
on the transport term, BEFORE it is published to the #921 terms and folded into
the cap, and on none of the others: the ADC and scan terms do not depend on row
length, and the SD-writer term is the ISR-ceiling placeholder for CSV/JSON
(scaling it only invented a published number, fw#1755 audit r1). It also pins
the helper's inputs, exactly (fw#1755 audit r3 showed a looser check passing
with the raw-mode test inverted and with the two precisions swapped):
  - the cap function reads VoltagePrecision, DefaultVoltagePrecision and
    RawOutputMode ONCE each, into `precision`, `refPrecision` and `rawOutput`,
    and the NQ1 additive term and the helper both use those locals;
  - the helper's parameters, its call to StreamingPrec_ScaleByteTerm and the
    cap function's call to it pass them in order, runtime precision first;
  - the helper returns the term unchanged when, and only when, rawOutput is set
    (integer codes do not lengthen with precision, fw#1755 audit r1).

Exit 0 = wired, 1 = not (each failure printed).
"""
import re
import sys
from pathlib import Path

SRC = Path(__file__).resolve().parent / '../../firmware/src/services/streaming.c'
HELPER = 'Streaming_PrecisionScaledByteTerm'


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def body_of(text, signature_re):
    m = re.search(signature_re, text)
    if not m:
        return None
    i = text.index('{', m.end() - 1)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == '{':
            depth += 1
        elif text[j] == '}':
            depth -= 1
            if depth == 0:
                return text[i:j + 1]
    return None


def args_of(text, callee):
    """Argument list of every call to `callee`, whitespace removed."""
    out = []
    for m in re.finditer(r'\b' + callee + r'\s*\(', text):
        depth, j = 1, m.end()
        while depth and j < len(text):
            depth += {'(': 1, ')': -1}.get(text[j], 0)
            j += 1
        out.append(re.sub(r'\s+', '', text[m.end():j - 1]))
    return out


HELPER_PARAMS = ['uint32_thz', 'StreamingEncodingenc', 'uint32_tnChannels',
                 'uint32_tprecision', 'uint32_trefPrecision', 'boolrawOutput']
SCALE_ARGS = 'hz,kind,nChannels,precision,refPrecision'
CALL_ARGS = 'transportMax,enc,total,precision,refPrecision,rawOutput'
READS = (  # field read once in the cap function, and the local it goes into
    ('VoltagePrecision', r'const\s+uint32_t\s+precision\s*=\s*\(\s*uint32_t\s*\)\s*sc\s*->\s*VoltagePrecision\s*;'),
    ('DefaultVoltagePrecision', r'const\s+uint32_t\s+refPrecision\s*=\s*\(\s*bc\s*!=\s*NULL\s*\)\s*\?\s*\(\s*uint32_t\s*\)\s*bc\s*->\s*DefaultVoltagePrecision\s*:\s*precision\s*;'),
    ('RawOutputMode', r'const\s+bool\s+rawOutput\s*=\s*sc\s*->\s*RawOutputMode\s*;'),
)


def main():
    fails = []
    src = strip_comments(SRC.read_text(encoding='utf-8', errors='replace'))

    if '#include "StreamingPrecisionCap.h"' not in src:
        fails.append('streaming.c does not include StreamingPrecisionCap.h')

    sig = re.search(r'static\s+uint32_t\s+' + HELPER + r'\s*\(([^)]*)\)\s*\{', src)
    helper = body_of(src, r'static\s+uint32_t\s+' + HELPER + r'\s*\([^)]*\)\s*\{')
    if helper is None or sig is None:
        fails.append(f'{HELPER} is not defined')
    else:
        params = [re.sub(r'\s+', '', x) for x in sig.group(1).split(',')]
        if params != HELPER_PARAMS:
            fails.append(f'{HELPER} parameters are {params}, expected {HELPER_PARAMS}')
        if args_of(helper, 'StreamingPrec_ScaleByteTerm') != [SCALE_ARGS]:
            fails.append(f'{HELPER} must call StreamingPrec_ScaleByteTerm({SCALE_ARGS}) once')
        if not re.search(r'if\s*\(\s*rawOutput\s*\)\s*\{\s*return\s+hz\s*;\s*\}', helper):
            fails.append(f'{HELPER} does not return the term unchanged when rawOutput is set')
        if len(re.findall(r'\brawOutput\b', helper)) != 1:
            fails.append(f'{HELPER} uses rawOutput other than in its one early return')
        if re.search(r'->', helper):
            fails.append(f'{HELPER} reads a config field itself; it must take plain values')
        for enc in ('Streaming_Csv', 'Streaming_CsvCompact', 'Streaming_Json'):
            if not re.search(r'case\s+' + enc + r'\s*:', helper):
                fails.append(f'{HELPER} has no case for {enc}')

    cap = body_of(src, r'uint32_t\s+Streaming_ComputeMaxFreqTermsForConfigIface\s*\([^)]*\)\s*\{')
    if cap is None:
        fails.append('Streaming_ComputeMaxFreqTermsForConfigIface not found')
    else:
        for var, term in (('transportMax', 'termTransport'),):
            scale = re.search(r'\b' + var + r'\s*=\s*' + HELPER + r'\s*\(\s*' + var + r'\s*,', cap)
            publish = re.search(r'\b' + term + r'\s*=\s*' + var + r'\s*;', cap)
            fold = re.search(r'if\s*\(\s*' + var + r'\s*<\s*maxFreq\s*\)', cap)
            if not scale:
                fails.append(f'{var} is not scaled with {HELPER}')
            elif not publish or not fold:
                fails.append(f'{var} is not published to {term} and folded into maxFreq')
            elif not (scale.start() < publish.start() and scale.start() < fold.start()):
                fails.append(f'{var} is scaled AFTER it is published or folded')
        for var in ('termAdc', 'termScan', 'scanMax', 'sdMax', 'termSd'):
            if re.search(r'\b' + var + r'\s*=\s*' + HELPER, cap):
                fails.append(f'{var} is scaled, but only the transport term stands for bytes')
        calls = args_of(cap, HELPER)
        if calls != [CALL_ARGS]:
            fails.append(f'{HELPER} must be called once as ({CALL_ARGS}); found {calls}')
        for field, decl in READS:
            n = len(re.findall(r'->\s*' + field + r'\b', cap))
            if n != 1 or not re.search(decl, cap):
                fails.append(f'{field} must be read exactly once in the cap function, into '
                             f'its local (found {n} reads)')
        add = args_of(cap, 'Streaming_AdcAdditiveCap_NQ1')
        if len(add) != 1 or not add[0].endswith(',precision'):
            fails.append('the NQ1 additive term does not take the once-read precision')

    for f in fails:
        print('FAIL:', f)
    if fails:
        return 1
    print('check_1748_precision_cap_wiring: OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
