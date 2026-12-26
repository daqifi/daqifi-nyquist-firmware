#!/usr/bin/env python3
"""#1748: the byte-bound transport cap term is scaled for the voltage precision.

test_1748_precision_cap.c pins the arithmetic in StreamingPrecisionCap.h. This
pins the other half: that Streaming_ComputeMaxFreqTermsForConfigIface USES it
on the transport term, BEFORE it is published to the #921 terms and folded into
the cap, and on none of the others: the ADC and scan terms do not depend on row
length, and the SD-writer term is the ISR-ceiling placeholder for CSV/JSON
(scaling it only invented a published number, fw#1755 audit r1). It also pins
the helper's inputs: the runtime precision against the board's default
precision, and raw output mode returning the term unchanged (integer codes do
not lengthen with precision, fw#1755 audit r1).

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


def main():
    fails = []
    src = strip_comments(SRC.read_text(encoding='utf-8', errors='replace'))

    if '#include "StreamingPrecisionCap.h"' not in src:
        fails.append('streaming.c does not include StreamingPrecisionCap.h')

    helper = body_of(src, r'static\s+uint32_t\s+' + HELPER + r'\s*\([^)]*\)\s*\{')
    if helper is None:
        fails.append(f'{HELPER} is not defined')
    else:
        if not re.search(r'StreamingPrec_ScaleByteTerm\s*\(', helper):
            fails.append(f'{HELPER} does not call StreamingPrec_ScaleByteTerm')
        if not re.search(r'->\s*VoltagePrecision', helper):
            fails.append(f'{HELPER} does not read the runtime VoltagePrecision')
        if not re.search(r'->\s*DefaultVoltagePrecision', helper):
            fails.append(f'{HELPER} does not read the board DefaultVoltagePrecision')
        if not re.search(r'if\s*\([^)]*->\s*RawOutputMode[^)]*\)\s*\{\s*return\s+hz\s*;', helper):
            fails.append(f'{HELPER} does not return the term unchanged in raw output mode')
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
        n = len(re.findall(HELPER + r'\s*\(', cap))
        if n != 1:
            fails.append(f'{HELPER} is called {n} times in the cap function, expected 1')

    for f in fails:
        print('FAIL:', f)
    if fails:
        return 1
    print('check_1748_precision_cap_wiring: OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
