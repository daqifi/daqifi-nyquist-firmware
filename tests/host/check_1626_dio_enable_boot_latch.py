#!/usr/bin/env python3
"""#1626: GPIO_Initialize() must leave every DIO terminal output buffer DISABLED.

Each DIO channel's terminal buffer has an enable pin. For eight channels the
enable is active-low (EnableInverted = true in the DIO table), so an enable
pin that GPIO_Initialize() makes an output at latch 0 switches that buffer ON,
driving the terminal from a PIC pin that is still a high-Z input, until
DIO_InitHardware() runs in the first task after the scheduler starts.

Checks, all read from the sources:
  1. plib_gpio.c: after GPIO_Initialize() every DIO enable pin is an output
     latched to its channel's DISABLED level, and NO write in the function
     ever leaves one as an output at its enabled (or an unknown) level, or
     turns one from an output back into an input, even briefly. The LAT/TRIS
     writes are simulated in order from two starting points: the
     bootloader's port state (the handoff) and reset (all inputs, latch
     unknown; a standalone image).
     The simulation is only sound for straight-line code made of the
     statements the generator emits, so every statement in the function must
     match one of those shapes (SHAPES below). Anything else (a call, a
     branch, a return, a decimal or octal constant in a register write) fails
     the check: re-check such a change by hand, then extend SHAPES.
  2. core.yml (the MCC project the file is generated from): each DIO_EN_n
     pin's BSP_PIN_<n>_LAT agrees with that latch, so a regeneration
     reproduces the fix instead of reverting it.
  3. The bootloader's system_config.h drives every enable pin to the same
     disabled level, so the bootloader-to-app handoff has no transition.
Then requires each mutant to fail, and to fail with its own expected message.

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
ALL = 0xFFFFFFFF   # TRISx resets to all ones (every pin an input)
PORTS = 'ABCDEFGHJK'


def read(key):
    with open(os.path.join(ROOT, P[key]), encoding='utf-8') as f:
        return f.read().replace('\r\n', '\n')


HEX = r'0x[0-9a-fA-F]+U'
DEC = r'(?:0|[1-9][0-9]*)'     # no leading zero: that would be octal
# The statement shapes GPIO_Initialize() is generated with. Each is matched
# against a whole statement with its whitespace collapsed to single spaces.
SHAPES = [
    ('latch or direction write', r'(?P<reg>LAT|TRIS)(?P<port>[A-K])(?P<op>SET|CLR|INV)? = (?P<val>%s)' % HEX),
    ('port configuration write', r'(?:ODC|ANSEL|CNPU|CNPD|CNEN)[A-K](?:SET|CLR)? = %s' % HEX),
    ('change-notice control', r'CNCON([A-K])SET = _CNCON\1_[A-Z]+_MASK(?: \| _CNCON\1_[A-Z]+_MASK)*'),
    ('change-notice interrupt enable', r'IEC\dSET = _IEC\d_CN[A-K]IE_MASK'),
    ('dummy port read', r'PORT[A-K]'),
    ('system unlock key', r'SYSKEY = %s' % HEX),
    ('PPS lock', r'CFGCONbits\.IOLOCK = [01]U'),
    ('PPS select', r'(?!(?:LAT|TRIS|PORT|ODC|ANSEL|CN)[A-K])[A-Z][A-Z0-9]*R = %s' % DEC),
    ('loop index declaration', r'uint32_t i'),
    ('callback-table pin', r'portPinCbObj\[%s \+ %s\]\.pin = GPIO_PIN_R[A-K]%s' % (DEC, DEC, DEC)),
    ('callback-table loop', r'@CALLBACK_TABLE_LOOP@'),
]
# The one loop the generator emits; replaced by a token before splitting, so
# a loop with anything else in it does not match and fails as its pieces.
LOOP = re.compile(r'for\s*\(\s*i\s*=\s*0U\s*;\s*i\s*<\s*%sU\s*;\s*i\s*\+\+\s*\)\s*'
                  r'\{\s*portPinCbObj\s*\[\s*i\s*\]\s*\.\s*callback\s*=\s*NULL\s*;\s*\}' % DEC)


def statements(plib_c):
    """(statements, errors): GPIO_Initialize()'s statements as (shape, match)
    pairs, and an error for each statement that matches no generator shape."""
    init = re.search(r'void GPIO_Initialize\s*\(\s*void\s*\)\s*\{(.*?)^\}', plib_c, re.S | re.M)
    if not init:
        return [], ['plib_gpio.c: GPIO_Initialize() not found']
    body = re.sub(r'/\*.*?\*/|//[^\n]*', ' ', init.group(1), flags=re.S)
    body = LOOP.sub('@CALLBACK_TABLE_LOOP@;', body)
    out, errs = [], []
    for raw in body.split(';'):
        s = ' '.join(raw.split())
        if not s:
            continue
        for shape, rx in SHAPES:
            m = re.fullmatch(rx, s)
            if m:
                out.append((shape, m))
                break
        else:
            errs.append('plib_gpio.c GPIO_Initialize: %r is not a generator statement shape; '
                        'check it by hand, then extend SHAPES' % s)
    return out, errs


def simulate(stmts, start, watch):
    """Run the latch/direction writes in order from `start` ((tris, lat,
    known) dicts per port) and return (final_state, errors). After EACH
    write, a watched enable (name, port, bit, off) must not be an output at
    its enabled or an unknown level, and must not have gone from output to
    input: either is a pulse or a float on the terminal, not a pass."""
    tris, lat, known = (dict(d) for d in start)
    errs, flagged = [], set()
    for shape, m in stmts:
        if shape != 'latch or direction write':
            continue
        reg, port, op, v = m.group('reg'), m.group('port'), m.group('op'), int(m.group('val')[2:-1], 16)
        before = tris.get(port, ALL)
        if reg == 'TRIS':
            tris[port] = {None: v, 'SET': before | v, 'CLR': before & ~v, 'INV': before ^ v}[op]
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
        for name, wport, bit, off in watch:
            if wport != port or name in flagged:
                continue
            now_input = (tris.get(port, ALL) >> bit) & 1
            if now_input and not (before >> bit) & 1:
                why = 'went from output to input (floats)'
            elif now_input:
                continue
            elif not (known.get(port, 0) >> bit) & 1:
                why = 'an output at an UNKNOWN level'
            elif ((lat[port] >> bit) & 1) != off:
                why = 'an output at its ENABLED level'
            else:
                continue
            flagged.add(name)
            errs.append('%s: %s after %r' % (name, why, m.group(0)))
    return (tris, lat, known), errs


def check(src):
    """Return a list of failure strings (empty = pass)."""
    errs = []
    en_port = {int(n): p for n, p in re.findall(r'#define DIO_EN_(\d+)_PORT GPIO_PORT_([A-K])\b', src['pins'])}
    rows = re.findall(r'\{\s*DIO_(\d+)_PORT,\s*PORTS_BIT_POS_\d+,\s*DIO_EN_(\d+)_PORT,\s*PORTS_BIT_POS_(\d+),\s*(true|false),',
                      src['table'])
    if sorted(int(r[0]) for r in rows) != list(range(N_DIO)):
        return ['DIO table: expected rows for DIO 0..%d, parsed %s' % (N_DIO - 1, [r[0] for r in rows])]

    pin_of = {int(n): (p, int(b)) for n, p, b in re.findall(r'#define DIO_EN_(\d+)_PIN\s+GPIO_PIN_R([A-K])(\d+)\b', src['plib_h'])}
    core_lat = {}
    for pin, name in re.findall(r'BSP_PIN_(\d+)_FUNCTION_NAME:\n(?:.*\n){0,6}?\s+value: (DIO_EN_\d+)\n', src['core']):
        m = re.search(r'BSP_PIN_%s_LAT:\n(?:.*\n){0,6}?\s+value: (.*)\n' % pin, src['core'])
        core_lat[int(name.split('_')[-1])] = (m.group(1).strip() if m else '')
    btl = {k: int(v, 16) for k, v in re.findall(r'#define SYS_PORT_([A-K]_(?:TRIS|LAT))\s+0x([0-9A-Fa-f]+)', src['btl'])}

    enables = []
    for dio, en_dio, bit, inv in rows:
        port, bit = en_port.get(int(en_dio)), int(bit)
        # (dio, name, port, bit, off, active): `off` is the level that DISABLES the buffer
        enables.append((int(dio), 'DIO%s enable R%s%d' % (dio, port, bit), port, bit,
                        1 if inv == 'true' else 0, 'low' if inv == 'true' else 'high'))
    watch = [(name, port, bit, off) for _, name, port, bit, off, _ in enables]

    stmts, shape_errs = statements(src['plib_c'])
    if shape_errs:
        return errs + shape_errs                     # the simulation would not be sound
    # Two starting points: the bootloader's port state (the handoff on a
    # bootloader-linked board) and reset (every pin an input, latch unknown;
    # a standalone image).
    starts = [('bootloader handoff', ({p: btl.get(p + '_TRIS', ALL) for p in PORTS},
                                      {p: btl.get(p + '_LAT', 0) for p in PORTS},
                                      {p: ALL for p in PORTS if p + '_LAT' in btl})),
              ('from reset', ({}, {}, {}))]
    finals = []
    for label, start in starts:
        final, sim_errs = simulate(stmts, start, watch)
        errs += ['%s: %s' % (label, e) for e in sim_errs]
        finals.append((label, final))

    for dio, name, port, bit, off, active in enables:
        if pin_of.get(dio) != (port, bit):
            errs.append('%s: plib_gpio.h names DIO_EN_%d_PIN %s' % (name, dio, pin_of.get(dio)))
        for label, (tris, lat, known) in finals:
            if (tris.get(port, ALL) >> bit) & 1:
                errs.append('%s: %s: not an output when GPIO_Initialize returns (floats at boot)' % (label, name))
            elif not (known.get(port, 0) >> bit) & 1:
                errs.append('%s: %s: GPIO_Initialize never sets its latch' % (label, name))
            elif ((lat[port] >> bit) & 1) != off:
                errs.append('%s: %s: GPIO_Initialize leaves latch %d, which ENABLES the buffer (active-%s)'
                            % (label, name, (lat[port] >> bit) & 1, active))
        want = 'High' if off else ''
        if core_lat.get(dio) != want:
            errs.append('%s: core.yml BSP_PIN LAT is %r, expected %r (a regeneration would revert plib_gpio.c)'
                        % (name, core_lat.get(dio), want))
        bt, bl = btl.get(port + '_TRIS'), btl.get(port + '_LAT')
        if bt is None or bl is None or (bt >> bit) & 1 or ((bl >> bit) & 1) != off:
            errs.append('%s: the bootloader does not hold it at the disabled level %d' % (name, off))
    return errs


def _after(anchor, extra):
    """Mutation: insert `extra` statements right after the `anchor` text."""
    return lambda t: t.replace(anchor, anchor + extra)


def _swap(old, new, count=-1):
    return lambda t: t.replace(old, new, count)


ENABLED = 'an output at its ENABLED level'
SHAPE = 'is not a generator statement shape'
# (name, file key(s), mutation(s), a substring the failure must contain)
MUTANTS = [
    # The fix itself reverted.
    ('LATJ reverted to 0', 'plib_c', _swap('LATJ = 0x414U;', 'LATJ = 0x0U;'), ENABLED),
    ('LATE reverted to 0', 'plib_c', _swap('LATE = 0x5U;', 'LATE = 0x0U;'), ENABLED),
    ('LATD reverted to 0', 'plib_c', _swap('LATD = 0x2080U;', 'LATD = 0x0U;'), ENABLED),
    ('LATA reverted to 0', 'plib_c', _swap('LATA = 0x20U;', 'LATA = 0x0U;'), ENABLED),
    ('active-high enable latched high', 'plib_c', _swap('LATJ = 0x414U;', 'LATJ = 0x494U;'), ENABLED),  # RJ7 = DIO8
    ('core.yml DIO_EN_9 LAT entry dropped', 'core',
     lambda t: re.sub(r'    BSP_PIN_135_LAT:\n(?:      .*\n)+?      type: String\n', '', t), 'core.yml BSP_PIN LAT'),
    ('DIO9 EnableInverted flipped', 'table',
     _swap('DIO_EN_9_PORT, PORTS_BIT_POS_0, true,', 'DIO_EN_9_PORT, PORTS_BIT_POS_0, false,'), ENABLED),
    # Later generator-shaped writes that undo the latch or float the pin (#1627 Codex rounds 2, 4, 6).
    ('LATECLR after LATE', 'plib_c', _after('LATE = 0x5U;', '\n    LATECLR = 0x1U;'), ENABLED),
    ('LATJINV toggles an enable', 'plib_c', _after('LATJ = 0x414U;', '\n    LATJINV = 0x4U;'), ENABLED),
    ('CLR-then-SET pulse', 'plib_c', _after('TRISECLR = 0x85U;', '\n    LATECLR = 0x4U;\n    LATESET = 0x4U;'), ENABLED),
    ('TRISESET leaves an enable floating', 'plib_c', _after('TRISECLR = 0x85U;', '\n    TRISESET = 0x1U;'),
     'went from output to input'),
    ('input-then-output float', 'plib_c', _after('TRISECLR = 0x85U;', '\n    TRISESET = 0x4U;\n    TRISECLR = 0x4U;'),
     'went from output to input'),
    ('direction set before the latch (reset start)', 'plib_c',
     _swap('    LATE = 0x5U; /* Initial Latch Value */\n    TRISECLR = 0x85U; /* Direction Control */',
           '    TRISECLR = 0x85U; /* Direction Control */\n    LATE = 0x5U; /* Initial Latch Value */'),
     'an output at an UNKNOWN level'),
    # Constructs outside the generator's shapes (#1627 Codex rounds 4 and 6).
    ('pin macro call', 'plib_c', _after('TRISJCLR = 0xb4b5U; /* Direction Control */', '\n    DIO_EN_9_Clear();'), SHAPE),
    ('pin macros, commented definition', ('plib_h', 'plib_c'),
     (_swap('#define DIO_EN_12_Clear()             (LATECLR = (1U<<2))',
            '#define DIO_EN_12_Clear()             (LATECLR = (1U<<2)) /* active low */'),
      _after('TRISECLR = 0x85U;', '\n    DIO_EN_12_Clear();\n    DIO_EN_12_Set();')), SHAPE),
    ('GPIO_PinWrite call', 'plib_c', _after('LATE = 0x5U;', '\n    GPIO_PinWrite(GPIO_PIN_RE0, false);'), SHAPE),
    ('compound LAT write', 'plib_c', _after('LATE = 0x5U;', '\n    LATE ^= 0x1U;'), SHAPE),
    ('early return', 'plib_c', _after('TRISECLR = 0x85U;', '\n    return;'), SHAPE),
    ('conditional return', 'plib_c', _after('ANSELECLR = 0xf0U;', '\n    if (RCONbits.POR) return;'), SHAPE),
    ('octal latch mask', 'plib_c', _after('ANSELECLR = 0xf0U;', '\n    LATECLR = 016U;'), SHAPE),
    ('octal latch value', 'plib_c', _after('TRISECLR = 0x85U;', '\n    LATE = 013U;'), SHAPE),
    ('a LAT write inside the callback-table loop', 'plib_c',
     _swap('portPinCbObj[i].callback = NULL;', 'portPinCbObj[i].callback = NULL;\n        LATECLR = 0x1U;'), SHAPE),
    # One near miss per remaining shape: each must be rejected, not matched loosely.
    ('port configuration write, decimal', 'plib_c', _swap('ODCASET = 0xcU;', 'ODCASET = 12U;'), SHAPE),
    ('change-notice control, extra term', 'plib_c',
     _swap('CNCONASET = _CNCONA_EDGEDETECT_MASK | _CNCONA_ON_MASK;',
           'CNCONASET = _CNCONA_EDGEDETECT_MASK | _CNCONA_ON_MASK | 0x1U;'), SHAPE),
    ('change-notice interrupt enable, literal', 'plib_c', _swap('IEC3SET = _IEC3_CNAIE_MASK;', 'IEC3SET = 0x1U;'), SHAPE),
    ('dummy port read turned into a write', 'plib_c', _swap('    PORTB;', '    PORTB = 0x0U;', 1), SHAPE),
    ('system unlock key, decimal', 'plib_c', _swap('SYSKEY = 0x00000000U;', 'SYSKEY = 0U;', 1), SHAPE),
    ('PPS lock, non-constant', 'plib_c', _swap('CFGCONbits.IOLOCK = 0U;', 'CFGCONbits.IOLOCK = LATE;'), SHAPE),
    ('PPS select, octal', 'plib_c', _swap('RPD1R = 12;', 'RPD1R = 014;'), SHAPE),
    ('PPS select naming a latch register', 'plib_c', _after('RPD1R = 12;', '\n    LATER = 5;'), SHAPE),
    ('loop index declaration with initialiser', 'plib_c', _swap('uint32_t i;', 'uint32_t i = LATE;'), SHAPE),
    ('callback-table pin, non-pin value', 'plib_c',
     _swap('portPinCbObj[1 + 0].pin = GPIO_PIN_RB3;', 'portPinCbObj[1 + 0].pin = LATE;'), SHAPE),
]


def main():
    src = {k: read(k) for k in P}
    errs = check(src)
    if errs:
        sys.exit('\n'.join(errs) + '\n#1626: a DIO terminal buffer is enabled (or floats) at boot. If plib_gpio.c '
                 'was regenerated, set the initial latch of the active-low DIO_EN pins HIGH in MCC.')
    for name, key, mutate, expect in MUTANTS:
        m = dict(src)
        keys = key if isinstance(key, tuple) else (key,)
        fns = mutate if isinstance(mutate, tuple) else (mutate,)
        for k, fn in zip(keys, fns):
            m[k] = fn(src[k])
            if m[k] == src[k]:
                sys.exit('#1626: mutant "%s" did not change %s (stale pattern)' % (name, P[k]))
        got = check(m)
        if not got:
            sys.exit('#1626: mutant "%s" PASSED; the check cannot see that defect' % name)
        if not any(expect in e for e in got):
            sys.exit('#1626: mutant "%s" failed, but not with %r:\n%s' % (name, expect, '\n'.join(got)))
    print('#1626: all %d DIO buffers disabled at GPIO_Initialize; %d mutants killed' % (N_DIO, len(MUTANTS)))


if __name__ == '__main__':
    main()
