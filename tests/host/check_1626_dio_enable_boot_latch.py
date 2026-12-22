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
     ever leaves one as an output at its enabled (or an unknown) level, even
     briefly. Every LAT/TRIS write is simulated in order, with the pin macros
     expanded, from two starting points: the bootloader's port state (the
     handoff) and reset (all inputs, latch unknown; a standalone image). A
     call, or a register access, that it cannot model fails the check.
  2. core.yml (the MCC project the file is generated from): each DIO_EN_n
     pin's BSP_PIN_<n>_LAT agrees with that latch, so a regeneration
     reproduces the fix instead of reverting it.
  3. The bootloader's system_config.h drives every enable pin to the same
     disabled level, so the bootloader-to-app handoff has no transition.
Then requires each mutant (a reverted latch line, a later write or a pulse that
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


COMMENT = re.compile(r'/\*.*?\*/|//[^\n]*', re.S)
REGISTER = re.compile(r'\b(LAT|TRIS|PORT)[A-K]')
KEYWORDS = ('for', 'while', 'if', 'switch', 'do', 'sizeof', 'return')


def _balanced(text, i, open_ch, close_ch):
    """Index just past the bracket matching text[i] == open_ch."""
    depth = 0
    for j in range(i, len(text)):
        depth += {open_ch: 1, close_ch: -1}.get(text[j], 0)
        if depth == 0:
            return j + 1
    return len(text)


def _control_blocks(body):
    """Text (header and body) of every loop or branch in `body`. A write in
    one runs a data-dependent number of times, so the in-order simulation
    cannot model it and the caller refuses it."""
    blocks = []
    for m in re.finditer(r'\b(for|while|if|switch|do|else)\b', body):
        i = m.end()
        while i < len(body) and body[i].isspace():
            i += 1
        if i < len(body) and body[i] == '(':
            i = _balanced(body, i, '(', ')')
            while i < len(body) and body[i].isspace():
                i += 1
        end = _balanced(body, i, '{', '}') if i < len(body) and body[i] == '{' else body.find(';', i) + 1 or len(body)
        blocks.append(body[m.start():end])
    return blocks


def simulate(plib_c, plib_h, start, watch):
    """Run every LAT/TRIS write in GPIO_Initialize() in order, from `start`
    ((tris, lat, known) dicts per port), and return (final_state, errors).

    After EACH write, every watched enable (name, port, bit, off) that is an
    output must hold its disabled level `off` with a known latch: a buffer
    switched on and back off inside the function is a pulse on the terminal,
    not a pass. The plib_gpio.h pin macros (DIO_EN_9_Clear() etc.) are
    expanded first, with comments stripped from both files. Anything left
    that this cannot model is a failure, not something to skip: a call that
    survives expansion, or a statement touching a LAT, TRIS or PORT register
    other than a plain constant write or a bare PORT read."""
    init = re.search(r'void GPIO_Initialize\s*\(\s*void\s*\)\s*\{(.*?)^\}', plib_c, re.S | re.M)
    if not init:
        return None, ['plib_gpio.c: GPIO_Initialize() not found']
    body = COMMENT.sub(' ', init.group(1))
    macros = dict(re.findall(r'^[ \t]*#define[ \t]+(\w+)\(\)[ \t]+(\(.*?\))[ \t]*$', COMMENT.sub(' ', plib_h), re.M))
    body = re.sub(r'\b(\w+)\s*\(\s*\)', lambda m: macros.get(m.group(1), m.group(0)), body)
    errs = ['plib_gpio.c GPIO_Initialize: unmodelled call %r' % c
            for c in re.findall(r'\b[A-Za-z_]\w*\s*\(', body)
            if c.rstrip('( \t\n') not in KEYWORDS]
    errs += ['plib_gpio.c GPIO_Initialize: a LAT/TRIS/PORT access inside %r cannot be simulated in order' % b[:60]
             for b in _control_blocks(body) if REGISTER.search(b)]
    tris, lat, known = (dict(d) for d in start)
    flagged = set()
    for stmt in body.split(';'):
        s = stmt.strip()
        while s.startswith('(') and s.endswith(')'):
            s = s[1:-1].strip()
        if not REGISTER.search(s) or re.fullmatch(r'PORT[A-K]', s):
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
        for name, wport, bit, off in watch:
            if wport != port or name in flagged or (tris.get(port, ALL) >> bit) & 1:
                continue
            if not (known.get(port, 0) >> bit) & 1 or ((lat[port] >> bit) & 1) != off:
                flagged.add(name)
                errs.append('%s: an output at %s level after %r' % (
                    name, 'an UNKNOWN' if not (known.get(port, 0) >> bit) & 1 else 'its ENABLED',
                    ' '.join(s.split())))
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

    # Two starting points: the bootloader's port state (the handoff on a
    # bootloader-linked board) and reset (every pin an input, latch unknown;
    # a standalone image).
    starts = [('bootloader handoff', ({p: btl.get(p + '_TRIS', ALL) for p in 'ABCDEFGHJK'},
                                      {p: btl.get(p + '_LAT', 0) for p in 'ABCDEFGHJK'},
                                      {p: ALL for p in 'ABCDEFGHJK' if p + '_LAT' in btl})),
              ('from reset', ({}, {}, {}))]
    finals = []
    for label, start in starts:
        final, sim_errs = simulate(src['plib_c'], src['plib_h'], start, watch)
        errs += ['%s: %s' % (label, e) for e in sim_errs]
        if final is None:
            return errs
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
    # #1627 Codex re-gate: a macro the parser misses, and a pulse the final state hides.
    ('commented macro definition, then a call', ('plib_h', 'plib_c'),
     (lambda t: t.replace('#define DIO_EN_12_Clear()             (LATECLR = (1U<<2))',
                          '#define DIO_EN_12_Clear()             (LATECLR = (1U<<2)) /* active low */'),
      lambda t: t.replace('TRISECLR = 0x85U;', 'TRISECLR = 0x85U;\n    DIO_EN_12_Clear();'))),
    ('unknown call left in GPIO_Initialize', 'plib_c',
     lambda t: t.replace('TRISECLR = 0x85U;', 'TRISECLR = 0x85U;\n    DIO_EN_12_Pulse();')),
    ('CLR-then-SET pulse via the pin macros', 'plib_c',
     lambda t: t.replace('TRISECLR = 0x85U;', 'TRISECLR = 0x85U;\n    DIO_EN_12_Clear();\n    DIO_EN_12_Set();')),
    ('CLR-then-SET pulse via raw writes', 'plib_c',
     lambda t: t.replace('TRISECLR = 0x85U;', 'TRISECLR = 0x85U;\n    LATECLR = 0x4U;\n    LATESET = 0x4U;')),
    ('direction set before the latch (reset start)', 'plib_c',
     lambda t: t.replace('    LATE = 0x5U; /* Initial Latch Value */\n    TRISECLR = 0x85U; /* Direction Control */',
                         '    TRISECLR = 0x85U; /* Direction Control */\n    LATE = 0x5U; /* Initial Latch Value */')),    ('a LAT write inside the callback-table loop', 'plib_c',
     lambda t: t.replace('portPinCbObj[i].callback = NULL;', 'portPinCbObj[i].callback = NULL;\n        LATECLR = 0x1U;')),
]


def main():
    src = {k: read(k) for k in P}
    errs = check(src)
    if errs:
        sys.exit('\n'.join(errs) + '\n#1626: a DIO terminal buffer is enabled (or floats) at boot. If plib_gpio.c '
                 'was regenerated, set the initial latch of the active-low DIO_EN pins HIGH in MCC.')
    for name, key, mutate in MUTANTS:
        m = dict(src)
        keys = key if isinstance(key, tuple) else (key,)
        fns = mutate if isinstance(mutate, tuple) else (mutate,)
        for k, fn in zip(keys, fns):
            m[k] = fn(src[k])
            if m[k] == src[k]:
                sys.exit('#1626: mutant "%s" did not change %s (stale pattern)' % (name, P[k]))
        if not check(m):
            sys.exit('#1626: mutant "%s" PASSED; the check cannot see that defect' % name)
    print('#1626: all %d DIO buffers disabled at GPIO_Initialize; %d mutants killed' % (N_DIO, len(MUTANTS)))


if __name__ == '__main__':
    main()
