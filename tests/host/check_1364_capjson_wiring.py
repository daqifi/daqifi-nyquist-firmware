#!/usr/bin/env python3
"""#1364: prove CONF:CAP:JSON?'s number helper is ROUTED to Util/DoubleFmt.h.

test_1364_double_text.c proves daqifi_double_to_str never returns mangled
text. It cannot prove CapJsonDouble CALLS it. The helper could still format
with a fixed "%.17g", which is the #1364 defect itself, and every host
assertion would pass while the device kept emitting "0.09/99999999999999".

Runs inside the test binary's own Makefile recipe, not as a sibling target,
so the two halves of one claim (the formatter is right, the formatter is
reached) cannot be skipped separately. Same shape as
check_1156_doublefmt_wiring.py.

Comments are removed by a small C lexer, NOT a regex, before anything is
matched. The function's own comment necessarily names "%.17g" and the
formatter, and a check that matched prose would pass on its documentation.

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', '..', 'firmware', 'src', 'services', 'SCPI',
                   'SCPIInterface.c')
FUNC = 'CapJsonDouble'
FORMATTER = 'daqifi_double_to_str'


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


def function_body(code, name):
    """(start_line, body text) of the DEFINITION of `name`, by brace matching."""
    m = re.search(r'\bstatic\s+void\s+%s\s*\([^;{]*\)\s*\{' % re.escape(name),
                  code)
    if not m:
        return None, None
    depth, i = 1, m.end()
    while i < len(code) and depth:
        if code[i] == '{':
            depth += 1
        elif code[i] == '}':
            depth -= 1
        i += 1
    return code.count('\n', 0, m.start()) + 1, code[m.end():i - 1]


def main():
    if not os.path.exists(SRC):
        print('MISSING: %s' % SRC)
        return 1
    code = strip_comments(open(SRC, encoding='utf-8', errors='replace').read())
    problems = []

    line, body = function_body(code, FUNC)
    if body is None:
        print('%s: no definition of %s found' % (SRC, FUNC))
        return 1

    # 1. The helper renders through the shared formatter.
    if not re.search(r'\b%s\s*\(' % FORMATTER, body):
        problems.append('%s (line %d) does not call %s' % (FUNC, line, FORMATTER))

    # 2. ...and formats no number itself. The only literal it may print is the
    #    JSON null. Any other format string is a second, unchecked rendering.
    for lit in re.findall(r'"((?:[^"\\]|\\.)*)"', body):
        if lit != 'null':
            problems.append('%s (line %d) formats its own text: "%s"'
                            % (FUNC, line, lit))

    # 3. The fixed width #1364 removed does not come back anywhere in the file.
    for i, ln in enumerate(code.splitlines(), 1):
        if re.search(r'"[^"]*%\.17l?g', ln):
            problems.append('SCPIInterface.c:%d formats with a fixed %%.17g: %s'
                            % (i, ln.strip()))

    # 4. Both calibration coefficients are emitted through the helper.
    for coeff in ('calM', 'calB'):
        if not re.search(r'\b%s\s*\([^;]*\b%s\s*\)' % (FUNC, coeff), code):
            problems.append('%s is not rendered through %s' % (coeff, FUNC))

    if problems:
        print('#1364 wiring check FAILED:')
        for p in problems:
            print('  - ' + p)
        return 1
    print('#1364 wiring check: %s renders through %s; no fixed %%.17g'
          % (FUNC, FORMATTER))
    return 0


if __name__ == '__main__':
    sys.exit(main())
