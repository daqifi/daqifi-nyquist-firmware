#!/usr/bin/env python3
"""#910: write app_SystemInit's voltage-precision steps, in SOURCE ORDER.

Usage: gen_910_boot_steps.py APP_SRC BOARD_DIR OUT

The defect was an order: the first save ran before the runtime config existed.
So the host test must run the steps as the source orders them, and not in an
order this test assumes. Each step must occur exactly once in app_SystemInit,
comments removed; otherwise the build stops. Also writes the three boards'
DefaultVoltagePrecision.
"""
import re
import sys

STEPS = (
    r'DaqifiSettingsType topLevelType = DaqifiSettings_TopLevelSettings;',
    r'daqifi_settings_Update\(DaqifiSettings_TopLevelSettings,[^;]*;',
    r'InitBoardRuntimeConfig\([^;]*;',
    r'ApplySavedVoltagePrecision\([^;]*;',
)


def strip_comments(s):
    return re.sub(r'/\*.*?\*/|//[^\n]*', ' ', s, flags=re.S)


def main(app, boards, out):
    src = open(app, encoding='utf-8').read().replace('\r\n', '\n')
    m = re.search(r'^void app_SystemInit\(\) \{\n(.*?)^\}', src, re.S | re.M)
    if not m:
        sys.exit('gen_910: app_SystemInit() not found')
    body = strip_comments(m.group(1))
    found = []
    for pat in STEPS:
        hits = list(re.finditer(pat, body))
        if len(hits) != 1:
            sys.exit('gen_910: %d matches in app_SystemInit for %s, want 1'
                     % (len(hits), pat))
        found.append((hits[0].start(), ' '.join(hits[0].group(0).split())))
    if re.search(r'VoltagePrecision\s*=[^=]', body):
        sys.exit('gen_910: app_SystemInit assigns VoltagePrecision itself; '
                 'this test would not run that step')
    with open(out, 'w', encoding='utf-8') as f:
        for n in (1, 2, 3):
            text = strip_comments(open('%s/NQ%dBoardConfig.c' % (boards, n),
                                       encoding='utf-8').read())
            v = re.findall(r'\.DefaultVoltagePrecision\s*=\s*(\d+)', text)
            if len(v) != 1:
                sys.exit('gen_910: NQ%d declares %d precision defaults' % (n, len(v)))
            f.write('#define NQ%d_DEFAULT_PRECISION %s\n' % (n, v[0]))
        f.write('#define BOOT_STEPS() do { \\\n')
        for _, text in sorted(found):
            f.write('    %s \\\n' % text)
        f.write('} while (0)\n')


if __name__ == '__main__':
    main(*sys.argv[1:])
