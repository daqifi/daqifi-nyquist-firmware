#!/usr/bin/env python3
"""#1626: GPIO_Initialize() must leave every DIO terminal output buffer DISABLED.

Each DIO channel's terminal buffer has an enable pin. For eight channels the
enable is active-low (EnableInverted = true in the DIO table), so an enable
pin that GPIO_Initialize() makes an output at latch 0 switches that buffer ON,
driving the terminal from a PIC pin that is still a high-Z input, until
DIO_InitHardware() runs in the first task after the scheduler starts.

Checks, all read from the sources:
  1. plib_gpio.c: after GPIO_Initialize() every DIO enable pin is an output
     latched to its channel's DISABLED level. Every LAT/TRIS write in the
     function is simulated in order (pin macros expanded), and one it cannot
     model fails the check.
  2. core.yml (the MCC project the file is generated from): each DIO_EN_n
     pin's BSP_PIN_<n>_LAT agrees with that latch, so a regeneration
     reproduces the fix instead of reverting it.
  3. The bootloader's system_config.h drives every enable pin to the same
     disabled level, so the bootloader-to-app handoff has no transition.
Then requires each mutant (a reverted latch line, a later write that
re-enables or floats a buffer, an unmodelled write, a dropped core.yml entry,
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


ALL = 0xFFFFFFFF   # TRISx resets to all ones (every pin an input)


def _value(text):
    """Integer value of a constant the generator writes: 0x..U, decimal, or (1U<<n)."""
    t = text.strip()
    while t.startswith('(') and t.endswith(')'):
        t = t[1:-1].strip()
    m = re.fullmatch(r'0[xX]([0-9a-fA-F]+)[uU]?|(\d+)[uU]?|1[uU]?\s*<<\s*(\d+)', t)
    if not m:
        return None
    if m.group(1):
        return int(m.group(1), 16)
    return int(m.group(2)) if m.group(2) else 1 << int(m.group(3))


def simulate(plib_c, plib_h):
    """Run every LAT/TRIS write in GPIO_Initialize() in order and return
    (tris, lat, known) per port, or a list of failure strings. The plib_gpio.h
    pin macros (DIO_EN_9_Clear() etc.) are expanded first. Any statement that
    touches a LAT, TRIS or PORT register in a way this cannot model is a
    failure, not something to skip: a write it cannot read is a write it
    cannot clear."""
    init = re.search(r'void GPIO_Initialize\s*\(\s*void\s*\)\s*\{(.*?)^\}', plib_c, re.S | re.M)
    if not init:
        return ['plib_gpio.c: GPIO_Initialize() not found']
    body = re.sub(r'/\*.*?\*/|//[^\n]*', ' ', init.group(1), flags=re.S)
    macros = dict(re.findall(r'^#define (\w+)\(\)\s+(\(.*\))\s*$', plib_h, re.M))
    body = re.sub(r'\b(\w+)\s*\(\s*\)', lambda m: macros.get(m.group(1), m.group(0)), body)
    errs = ['plib_gpio.c GPIO_Initialize: unmodelled GPIO call %r' % c
            for c in re.findall(r'\bGPIO_\w+\s*\(', body)]
    tris, lat, known = {}, {}, {}
    for stmt in body.split(';'):
        s = stmt.strip()
        while s.startswith('(') and s.endswith(')'):
            s = s[1:-1].strip()
        if not re.search(r'\b(LAT|TRIS|PORT)[A-K]', s) or re.fullmatch(r'PORT[A-K]', s):
            continue                                  # unrelated, or a dummy PORT read
        m = re.fullmatch(r'(LAT|TRIS)([A-K])(SET|CLR|INV)?\s*=\s*(.+)', s, re.S)
        v = _value(m.group(4)) if m else None
        if v is None:
            errs.append('plib_gpio.c GPIO_Initialize: unmodelled write %r' % ' '.join(s.split()))
            continue
        reg, port, op = m.group(1), m.group(2), m.group(3)
        if reg == 'TRIS':
            t = tris.get(port, ALL)
            tris[port] = {None: v, 'SET': t | v, 'CLR': t & ~v, 'INV': t ^ v}[op]
        else:
            l, k = lat.get(port, 0), known.get(port, 0)
            if op is None:
                lat[port], known[port] = v, ALL
            elif op == 'SET':
                lat[port], known[port] = l | v, k | v
            elif op == 'CLR':
                lat[port], known[port] = l & ~v, k | v
            else:
                lat[port] = l ^ v                     # INV of an unknown bit stays unknown
    return errs or (tris, lat, known)


def check(src):
    """Return a list of failure strings (empty = pass)."""
    errs = []
    en_port = {int(n): p for n, p in re.findall(r'#define DIO_EN_(\d+)_PORT GPIO_PORT_([A-K])\b', src['pins'])}
    rows = re.findall(r'\{\s*DIO_(\d+)_PORT,\s*PORTS_BIT_POS_\d+,\s*DIO_EN_(\d+)_PORT,\s*PORTS_BIT_POS_(\d+),\s*(true|false),',
                      src['table'])
    if sorted(int(r[0]) for r in rows) != list(range(N_DIO)):
        return ['DIO table: expected rows for DIO 0..%d, parsed %s' % (N_DIO - 1, [r[0] for r in rows])]

    state = simulate(src['plib_c'], src['plib_h'])
    if isinstance(state, list):
        return state
    tris, lat, known = state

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
        if (tris.get(port, ALL) >> bit) & 1:
            errs.append('%s: not an output when GPIO_Initialize returns (floats at boot)' % name)
        elif not (known.get(port, 0) >> bit) & 1:
            errs.append('%s: GPIO_Initialize never sets its latch (reset value decides)' % name)
        elif ((lat[port] >> bit) & 1) != off:
            errs.append('%s: GPIO_Initialize leaves latch %d, which ENABLES the buffer (active-%s)'
                        % (name, (lat[port] >> bit) & 1, 'low' if inv else 'high'))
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
    # Later writes in GPIO_Initialize() that undo the initial latch (#1627 Codex gate, finding 2).
    ('DIO_EN_9_Clear() after the port init', 'plib_c',
     lambda t: t.replace('TRISJCLR = 0xb4b5U; /* Direction Control */',
                         'TRISJCLR = 0xb4b5U; /* Direction Control */\n    DIO_EN_9_Clear();')),
    ('LATECLR after LATE', 'plib_c', lambda t: t.replace('LATE = 0x5U;', 'LATE = 0x5U;\n    LATECLR = 0x1U;')),
    ('LATJINV toggles an enable', 'plib_c', lambda t: t.replace('LATJ = 0x414U;', 'LATJ = 0x414U;\n    LATJINV = 0x4U;')),
    ('TRISESET leaves an enable floating', 'plib_c',
     lambda t: t.replace('TRISECLR = 0x85U;', 'TRISECLR = 0x85U;\n    TRISESET = 0x1U;')),
    ('unmodelled LAT write', 'plib_c', lambda t: t.replace('LATE = 0x5U;', 'LATE = 0x5U;\n    LATE ^= 0x1U;')),
    ('GPIO_PinWrite in GPIO_Initialize', 'plib_c',
     lambda t: t.replace('LATE = 0x5U;', 'LATE = 0x5U;\n    GPIO_PinWrite(GPIO_PIN_RE0, false);')),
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
