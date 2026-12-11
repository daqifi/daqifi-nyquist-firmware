#!/usr/bin/env python3
"""#1427: pin that the enable QUERY and the mask SETTER share one width.

test_1427_adc_mask_range.c proves AdcEnableMask_InRange accepts exactly the
masks a query of a given width can report. It cannot prove the firmware passes
the QUERY's width: a setter that bounded by its own user width (8 on NQ3)
would refuse the device's own NQ3 read-back, and a getter that computed its
own bound could drift away from the setter's. So this checks, in SCPIADC.c:

  W1  `AInModules.Data[0].Size` appears in code ONLY inside
      AdcEnableMaskWidth -- no site computes the width itself;
  W2  SCPI_ADCChanEnableGet calls AdcEnableMaskWidth;
  W3  ADCChanEnableSetClaimed calls AdcEnableMask_InRange(param1, w) where w
      is AdcEnableMaskWidth(pBoardConfig) itself or a local initialised from
      exactly that call and never reassigned -- the query's width, not a
      bound of its own;
  W4  that call comes BEFORE the mask branch stages anything (the first
      `maskTargets[` write) and before its critical section, so a refused
      mask changes nothing.

Comments are removed by a small C lexer, NOT a regex, before anything is
matched: the functions' own comments name these identifiers, and a check that
matched prose would pass on its documentation.

Runs inside the test binary's own Makefile recipe, so the behaviour test and
this wiring pin cannot be skipped separately (same shape as
check_1364_capjson_wiring.py).

    python3 check_1427_mask_width_wiring.py [SCPIADC.c]
    python3 check_1427_mask_width_wiring.py --self-test

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', '..', 'firmware', 'src', 'services', 'SCPI',
                   'SCPIADC.c')

WIDTH_FN = 'AdcEnableMaskWidth'
GETTER = 'SCPI_ADCChanEnableGet'
SETTER = 'ADCChanEnableSetClaimed'
RAW_WIDTH = re.compile(r'AInModules\s*\.\s*Data\s*\[\s*0\s*\]\s*\.\s*Size')


def strip_comments(text):
    """Blank C comments, keeping newlines (so line numbers survive) and
    leaving string and character literals intact."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in '"\'':
            q = c
            out.append(c)
            i += 1
            while i < n and text[i] != q:
                if text[i] == '\\' and i + 1 < n:
                    out.append(text[i:i + 2])
                    i += 2
                    continue
                out.append(text[i])
                i += 1
            if i < n:
                out.append(text[i])
                i += 1
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append('\n' * text.count('\n', i, j))
            i = j
        elif text.startswith('//', i):
            j = text.find('\n', i)
            i = n if j < 0 else j
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def function_span(code, name):
    """(body_start, body_end) offsets of the DEFINITION of `name`, by brace
    matching, or None. A prototype (ends in ';') is not a definition."""
    m = re.search(r'\b%s\s*\([^;{]*\)\s*\{' % re.escape(name), code)
    if not m:
        return None
    depth, i = 1, m.end()
    while i < len(code) and depth:
        if code[i] == '{':
            depth += 1
        elif code[i] == '}':
            depth -= 1
        i += 1
    return m.end(), i - 1


def check(text):
    """Return a list of findings ([] = wired)."""
    code = strip_comments(text)
    findings = []

    width = function_span(code, WIDTH_FN)
    getter = function_span(code, GETTER)
    setter = function_span(code, SETTER)
    for name, span in ((WIDTH_FN, width), (GETTER, getter), (SETTER, setter)):
        if span is None:
            findings.append('%s: definition not found' % name)
    if findings:
        return findings

    # W1
    for m in RAW_WIDTH.finditer(code):
        if not (width[0] <= m.start() < width[1]):
            line = code.count('\n', 0, m.start()) + 1
            findings.append('W1: line %d computes the query width itself '
                            '(AInModules.Data[0].Size outside %s)'
                            % (line, WIDTH_FN))
    if not RAW_WIDTH.search(code[width[0]:width[1]]):
        findings.append('W1: %s does not read AInModules.Data[0].Size'
                        % WIDTH_FN)

    # W2
    gbody = code[getter[0]:getter[1]]
    if not re.search(r'\b%s\s*\(' % WIDTH_FN, gbody):
        findings.append('W2: %s does not call %s' % (GETTER, WIDTH_FN))

    # W3
    sbody = code[setter[0]:setter[1]]
    call = re.search(r'\bAdcEnableMask_InRange\s*\(\s*param1\s*,\s*%s\s*\('
                     % WIDTH_FN, sbody)
    if not call:
        # The width may arrive through a local, but only one initialised
        # directly from the helper and never reassigned.
        via = re.search(r'\bAdcEnableMask_InRange\s*\(\s*param1\s*,\s*'
                        r'([A-Za-z_]\w*)\s*\)', sbody)
        if via:
            var = via.group(1)
            inits = re.findall(r'\b%s\s*=\s*([^;]*);' % re.escape(var), sbody)
            if (len(inits) == 1
                    and re.fullmatch(r'\s*%s\s*\(\s*pBoardConfig\s*\)\s*'
                                     % WIDTH_FN, inits[0])):
                call = via
    if not call:
        findings.append('W3: %s does not call AdcEnableMask_InRange(param1, '
                        '%s(...))' % (SETTER, WIDTH_FN))
        return findings
    others = [m for m in re.finditer(r'\bAdcEnableMask_InRange\s*\(', sbody)
              if m.start() != call.start()]
    if others:
        findings.append('W3: %s calls AdcEnableMask_InRange more than once'
                        % SETTER)

    # W4
    stage = re.search(r'\bmaskTargets\s*\[[^\]]*\]\s*=', sbody)
    crit = re.search(r'\btaskENTER_CRITICAL\s*\(', sbody)
    for what, m in (('the first maskTargets[] write', stage),
                    ('taskENTER_CRITICAL', crit)):
        if m is None:
            findings.append('W4: %s not found in %s' % (what, SETTER))
        elif m.start() < call.start():
            findings.append('W4: the range check comes after %s' % what)
    return findings


def self_test():
    """Prove the pin fires: the real source passes, each mutant fails."""
    with open(SRC, encoding='utf-8', errors='replace') as f:
        real = f.read()
    ok = True
    if check(real):
        print('SELF-TEST: the real source fails: %s' % check(real))
        ok = False
    call = 'AdcEnableMask_InRange(param1, queryWidth)'
    width_init = 'const size_t queryWidth = AdcEnableMaskWidth(pBoardConfig);'
    getter_loop = 'const size_t width = AdcEnableMaskWidth(pBoardConfig);'
    if call not in real or getter_loop not in real or width_init not in real:
        print('SELF-TEST: the mutation anchors are not in the source')
        return False
    mutants = {
        'setter bounds by the user width':
            real.replace(call, 'AdcEnableMask_InRange(param1, '
                               '(size_t) maxUserChannel + 1u)'),
        'setter local not from the helper':
            real.replace(width_init, 'const size_t queryWidth = '
                         '(size_t) maxUserChannel + 1u;'),
        'setter local reassigned':
            real.replace(width_init, width_init + ' queryWidth = 8u;'),
        'getter computes its own width':
            real.replace(getter_loop, 'const size_t width = '
                         'pBoardConfig->AInModules.Data[0].Size;'),
        'range check removed':
            real.replace(call, 'true'),
        'range check only in a comment':
            real.replace(call, 'true /* %s */' % call),
    }
    # The range check moved after the staging loop.
    body = function_span(real, SETTER)
    if body:
        s = real[body[0]:body[1]]
        start = s.find('if (!' + call + ')')
        end = s.find('}', s.find('return SCPI_RES_ERR;', start)) + 1
        block = s[start:end]
        crit = s.find('taskENTER_CRITICAL();')
        if start > 0 and crit > end:
            moved = s[:start] + s[end:crit] + block + '\n        ' + s[crit:]
            mutants['range check after staging'] = (
                real[:body[0]] + moved + real[body[1]:])
    if len(mutants) != 7:
        print('SELF-TEST: could not build every mutant (%d)' % len(mutants))
        ok = False
    for name, src in mutants.items():
        if src == real:
            print('SELF-TEST: mutant %r did not change the source' % name)
            ok = False
        elif not check(src):
            print('SELF-TEST: mutant %r PASSED the pin' % name)
            ok = False
    print('SELF-TEST: %s (%d mutants)' % ('OK' if ok else 'FAILED',
                                          len(mutants)))
    return ok


def main(argv):
    if argv[1:] == ['--self-test']:
        return 0 if self_test() else 1
    path = argv[1] if len(argv) > 1 else SRC
    with open(path, encoding='utf-8', errors='replace') as f:
        findings = check(f.read())
    for x in findings:
        print('check_1427: ' + x)
    if not findings:
        print('check_1427: wired (W1-W4)')
    return 1 if findings else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
