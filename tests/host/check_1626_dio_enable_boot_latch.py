#!/usr/bin/env python3
"""#1626: GPIO_Initialize() must leave every DIO terminal output buffer DISABLED.

Each DIO channel's terminal buffer has an enable pin. For eight channels the
enable is active-low (EnableInverted = true in the DIO table), so an enable
pin that GPIO_Initialize() makes an output at latch 0 switches that buffer ON,
driving the terminal from a PIC pin that is still a high-Z input, until
DIO_InitHardware() runs in the first task after the scheduler starts.

Checks, all read from the sources:
  1. plib_gpio.c: after GPIO_Initialize() every DIO enable pin is an output
     latched to its channel's DISABLED level.
  2. core.yml (the MCC project the file is generated from): each DIO_EN_n
     pin's BSP_PIN_<n>_LAT agrees with that latch, so a regeneration
     reproduces the fix instead of reverting it.
  3. The bootloader's system_config.h drives every enable pin to the same
     disabled level, so the bootloader-to-app handoff has no transition.
Then requires each mutant (a reverted latch line, a dropped core.yml entry,
a flipped EnableInverted) to fail.

Usage: check_1626_dio_enable_boot_latch.py
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '../..'))
P = {
    'pins': 'firmware/src/state/board/CommonBoardPinDefs.h',
    'table': 'firmware/src/state/board/CommonBoardConfig.h',
    'plib_c': 'firmware/src/config/default/peripheral/gpio/plib_gpio.c',
    'plib_h': 'firmware/src/config/default/peripheral/gpio/plib_gpio.h',
    'core': 'firmware/daqifi.X/daqifi_default/components/core.yml',
    'btl': 'bootloader/firmware/src/system_config/usbdevice_pic32mz_ef_sk/system_config.h',
}
N_DIO = 16


def read(key):
    with open(os.path.join(ROOT, P[key]), encoding='utf-8') as f:
        return f.read().replace('\r\n', '\n')


def check(src):
    """Return a list of failure strings (empty = pass)."""
    errs = []
    en_port = {int(n): p for n, p in re.findall(r'#define DIO_EN_(\d+)_PORT GPIO_PORT_([A-K])\b', src['pins'])}
    rows = re.findall(r'\{\s*DIO_(\d+)_PORT,\s*PORTS_BIT_POS_\d+,\s*DIO_EN_(\d+)_PORT,\s*PORTS_BIT_POS_(\d+),\s*(true|false),',
                      src['table'])
    if sorted(int(r[0]) for r in rows) != list(range(N_DIO)):
        return ['DIO table: expected rows for DIO 0..%d, parsed %s' % (N_DIO - 1, [r[0] for r in rows])]

    init = re.search(r'void GPIO_Initialize\s*\(\s*void\s*\)\s*\{(.*?)^\}', src['plib_c'], re.S | re.M)
    if not init:
        return ['plib_gpio.c: GPIO_Initialize() not found']
    body = init.group(1)

    def reg(name):
        m = re.findall(r'\b%s = 0x([0-9a-fA-F]+)U;' % name, body)
        return int(m[0], 16) if len(m) == 1 else None

    pin_of = {int(n): (p, int(b)) for n, p, b in re.findall(r'#define DIO_EN_(\d+)_PIN\s+GPIO_PIN_R([A-K])(\d+)\b', src['plib_h'])}
    core_lat = {}
    for pin, name in re.findall(r'BSP_PIN_(\d+)_FUNCTION_NAME:\n(?:.*\n){0,6}?\s+value: (DIO_EN_\d+)\n', src['core']):
        m = re.search(r'BSP_PIN_%s_LAT:\n(?:.*\n){0,6}?\s+value: (.*)\n' % pin, src['core'])
        core_lat[int(name.split('_')[-1])] = (m.group(1).strip() if m else '')
    btl = {k: int(v, 16) for k, v in re.findall(r'#define SYS_PORT_([A-K]_(?:TRIS|LAT))\s+0x([0-9A-Fa-f]+)', src['btl'])}

    for dio, en_dio, bit, inv in rows:
        dio, bit, inv = int(dio), int(bit), inv == 'true'
        port = en_port.get(int(en_dio))
        off = 1 if inv else 0                      # the level that DISABLES the buffer
        name = 'DIO%d enable R%s%d' % (dio, port, bit)
        if pin_of.get(dio) != (port, bit):
            errs.append('%s: plib_gpio.h names DIO_EN_%d_PIN %s' % (name, dio, pin_of.get(dio)))
        tris_clr, lat = reg('TRIS%sCLR' % port), reg('LAT%s' % port)
        if tris_clr is None or not (tris_clr >> bit) & 1:
            errs.append('%s: not made an output by GPIO_Initialize (floats at boot)' % name)
        elif lat is None or ((lat >> bit) & 1) != off:
            errs.append('%s: GPIO_Initialize latches %s, which ENABLES the buffer (active-%s)'
                        % (name, None if lat is None else (lat >> bit) & 1, 'low' if inv else 'high'))
        want = 'High' if off else ''
        if core_lat.get(dio) != want:
            errs.append('%s: core.yml BSP_PIN LAT is %r, expected %r (a regeneration would revert plib_gpio.c)'
                        % (name, core_lat.get(dio), want))
        bt, bl = btl.get(port + '_TRIS'), btl.get(port + '_LAT')
        if bt is None or bl is None or (bt >> bit) & 1 or ((bl >> bit) & 1) != off:
            errs.append('%s: the bootloader does not hold it at the disabled level %d' % (name, off))
    return errs


MUTANTS = [
    ('LATJ reverted to 0', 'plib_c', lambda t: t.replace('LATJ = 0x414U;', 'LATJ = 0x0U;')),
    ('LATE reverted to 0', 'plib_c', lambda t: t.replace('LATE = 0x5U;', 'LATE = 0x0U;')),
    ('LATD reverted to 0', 'plib_c', lambda t: t.replace('LATD = 0x2080U;', 'LATD = 0x0U;')),
    ('LATA reverted to 0', 'plib_c', lambda t: t.replace('LATA = 0x20U;', 'LATA = 0x0U;')),
    ('active-high enable latched high', 'plib_c', lambda t: t.replace('LATJ = 0x414U;', 'LATJ = 0x494U;')),  # RJ7 = DIO8
    ('core.yml DIO_EN_9 LAT entry dropped', 'core',
     lambda t: re.sub(r'    BSP_PIN_135_LAT:\n(?:      .*\n)+?      type: String\n', '', t)),
    ('DIO9 EnableInverted flipped', 'table',
     lambda t: t.replace('DIO_EN_9_PORT, PORTS_BIT_POS_0, true,', 'DIO_EN_9_PORT, PORTS_BIT_POS_0, false,')),
]


def main():
    src = {k: read(k) for k in P}
    errs = check(src)
    if errs:
        sys.exit('\n'.join(errs) + '\n#1626: a DIO terminal buffer is enabled (or floats) at boot. If plib_gpio.c '
                 'was regenerated, set the initial latch of the active-low DIO_EN pins HIGH in MCC.')
    for name, key, mutate in MUTANTS:
        m = dict(src)
        m[key] = mutate(src[key])
        if m[key] == src[key]:
            sys.exit('#1626: mutant "%s" did not change %s (stale pattern)' % (name, P[key]))
        if not check(m):
            sys.exit('#1626: mutant "%s" PASSED; the check cannot see that defect' % name)
    print('#1626: all %d DIO buffers disabled at GPIO_Initialize; %d mutants killed' % (N_DIO, len(MUTANTS)))


if __name__ == '__main__':
    main()
