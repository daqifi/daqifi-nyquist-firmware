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
     ever leaves one as an output at its enabled (or an unknown) level,
     open-drain at a disabled level of 1 (released, not driven high), or
     turns one from an output back into an input, even briefly. The
     LAT/TRIS/ODC writes are simulated in order from two starting points:
     the bootloader's port state (the handoff) and reset (all inputs, latch
     unknown, open-drain off; a standalone image).
     The simulation is only sound for straight-line code made of the
     statements the generator emits, so every statement in the function must
     match one of those shapes (SHAPES below). Anything else (a call, a
     branch, a return, a decimal or octal constant in a register write) fails
     the check: re-check such a change by hand, then extend SHAPES.
  2. core.yml (the MCC project the file is generated from): each DIO_EN_n
     pin's BSP_PIN_<n>_LAT agrees with that latch, so a regeneration
     reproduces the fix instead of reverting it.
  3. The bootloader's system_config.h drives every enable pin to the same
     disabled level (not open-drain), so the bootloader-to-app handoff has
     no transition.
The C sources are read the way the compiler reads them: lines ending in a
backslash are joined before comments are removed (SPLICE), and a #define the
checks depend on must be exactly one literal or name (macro_values), so a
macro body like `0x0005 & ~0x1U` is refused rather than read as 0x0005.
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


# C translation phase 2: a backslash at the end of a line joins it to the
# next, BEFORE comments are removed, so `// note \` swallows the next line.
# GCC (XC32 is GCC-based) also joins when only blanks follow the backslash, with
# a warning (GCC CPP manual, "Initial processing"). core.yml is YAML, not C.
SPLICE = re.compile(r'\\[ \t\f\v]*\n')
C_SOURCES = ('pins', 'table', 'plib_c', 'plib_h', 'btl')
# Comments, removed the way the compiler does it: one left-to-right scan in
# which a string or character literal is matched first and kept, so a "/*"
# inside a string opens no comment. Only the comment alternative is replaced.
_LEX = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|(/\*.*?\*/|//[^\n]*)', re.S)


def strip_comments(text):
    return _LEX.sub(lambda m: ' ' if m.group(1) else m.group(0), text)
# Trigraphs (`??/` is a backslash, `??=` a #) are replaced only in a
# standard-conforming -std mode; the project builds in GCC's GNU default, where
# they are not. Either way the reading would depend on a build flag, so no C
# source the check reads may contain one. None does.
TRIGRAPH = re.compile(r"\?\?[=/'()!<>-]")

HEX = r'0x[0-9a-fA-F]+U'
DEC = r'(?:0|[1-9][0-9]*)'     # no leading zero: that would be octal
WRITE = 'latch, direction or open-drain write'
CHAN = r'(?:0|[1-9][0-9]*)'      # a channel number as the macros spell it; 012 is not 12
# Every register name GPIO_Initialize's statement shapes can write or read.
REGISTER = r'(?:(?:LAT|TRIS|ODC|ANSEL|CNPU|CNPD|CNEN|CNCON)[A-K](?:SET|CLR|INV)?|PORT[A-K]|IEC\d(?:SET|CLR|INV)?|SYSKEY|CFGCON)'
OPEN_DRAIN = 'open-drain at its disabled level 1 (released, not driven high)'
NOT_LITERAL = 'literal or name'
# The statement shapes GPIO_Initialize() is generated with. Each is matched
# against a whole statement with its whitespace collapsed to single spaces.
SHAPES = [
    (WRITE, r'(?P<reg>LAT|TRIS|ODC)(?P<port>[A-K])(?P<op>SET|CLR|INV)? = (?P<val>%s)' % HEX),
    ('port configuration write', r'(?:ANSEL|CNPU|CNPD|CNEN)[A-K](?:SET|CLR)? = %s' % HEX),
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
    body = strip_comments(init.group(1))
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


def _apply(old, op, v):
    return {None: v, 'SET': old | v, 'CLR': old & ~v, 'INV': old ^ v}[op]


def simulate(stmts, start, watch):
    """Run the latch/direction/open-drain writes in order from `start`
    ((tris, lat, known, odc) dicts per port) and return (final_state,
    errors). After EACH write, a watched enable (name, port, bit, off) must
    not be an output at its enabled or an unknown level, nor open-drain at a
    disabled level of 1, and must not have gone from output to input: each
    is a pulse or a float on the terminal, not a pass."""
    tris, lat, known, odc = (dict(d) for d in start)
    errs, flagged = [], set()
    for shape, m in stmts:
        if shape != WRITE:
            continue
        reg, port, op, v = m.group('reg'), m.group('port'), m.group('op'), int(m.group('val')[2:-1], 16)
        before = tris.get(port, ALL)
        if reg == 'TRIS':
            tris[port] = _apply(before, op, v)
        elif reg == 'ODC':
            odc[port] = _apply(odc.get(port, 0), op, v)   # ODCx resets to 0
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
            elif off and (odc.get(port, 0) >> bit) & 1:
                why = OPEN_DRAIN
            else:
                continue
            flagged.add(name)
            errs.append('%s: %s after %r' % (name, why, m.group(0)))
    return (tris, lat, known, odc), errs


# A YAML key line may end in a comment (`BSP_PIN_135_OD: # RE0`).
YAML_EOL = r'[ \t]*(?:#[^\n]*)?\n'
UNREADABLE = '<present but unreadable>'


# A value core_value will read: one complete single-line scalar, quoted or a
# plain word. Anything else (empty, so continued on the next line; a block
# scalar; a flow collection; an anchor or alias; a trailing comment) is
# UNREADABLE rather than guessed at.
YAML_SCALAR = r"''|\"\"|'[^'\n]*'|\"[^\"\n]*\"|[A-Za-z0-9_.-]+"


def core_value(core, key):
    """The value of core.yml setting `key`: '' when the key appears nowhere,
    UNREADABLE when it appears but its value is not one YAML_SCALAR (so it
    never counts as absent), else the value text."""
    if not re.search(r'\b%s\b' % key, core):
        return ''
    m = re.search(r'^[ \t]*%s:%s(?:.*\n){0,6}?[ \t]+value:(.*)\n' % (key, YAML_EOL), core, re.M)
    if not m or not re.fullmatch(r'[ \t]+(?:%s)[ \t]*' % YAML_SCALAR, m.group(1)):
        return UNREADABLE
    return m.group(1).strip()


def macro_values(text, name_rx, body_rx, label):
    """({name: body match}, errors) for every `#define <name_rx> ...` in
    `text` (already spliced; `%:` is the digraph for #). The WHOLE body,
    comments removed, must match
    `body_rx`; anything else (an expression, a cast, a function-like macro) is
    an error, as is a name defined twice, because then the compiled value is
    not the one a partial read would see."""
    out, errs = {}, []
    for m in re.finditer(r'^[ \t\f\v]*(?:#|%%:)[ \t\f\v]*define[ \t\f\v]+(?P<name>%s)\b(?P<body>.*)$' % name_rx,
                         strip_comments(text), re.M):
        name, body = m.group('name'), m.group('body')
        b = re.fullmatch(r'\s*(?:%s)\s*' % body_rx, body)
        if not b:
            errs.append('%s: #define %s%s is not a single %s; check it by hand' % (label, name, body.rstrip(), NOT_LITERAL))
        elif name in out:
            errs.append('%s: %s is defined more than once' % (label, name))
        else:
            out[name] = b
    return out, errs


def check(src):
    """Return a list of failure strings (empty = pass)."""
    for k in C_SOURCES:
        if TRIGRAPH.search(src[k]):
            return ['%s: contains a trigraph, whose reading depends on -std; check it by hand' % P[k]]
    src = {k: SPLICE.sub('', v) if k in C_SOURCES else v for k, v in src.items()}
    defs, errs = macro_values(src['pins'], r'DIO_EN_%s_PORT' % CHAN, r'GPIO_PORT_(?P<p>[A-K])', P['pins'])
    en_port = {int(n.split('_')[2]): b.group('p') for n, b in defs.items()}
    rows = re.findall(r'\{\s*DIO_(\d+)_PORT,\s*PORTS_BIT_POS_\d+,\s*DIO_EN_(\d+)_PORT,\s*PORTS_BIT_POS_(\d+),\s*(true|false),',
                      strip_comments(src['table']))
    if sorted(int(r[0]) for r in rows) != list(range(N_DIO)):
        return ['DIO table: expected rows for DIO 0..%d, parsed %s' % (N_DIO - 1, [r[0] for r in rows])]

    defs, e = macro_values(src['plib_h'], r'DIO_EN_%s_PIN' % CHAN, r'GPIO_PIN_R(?P<p>[A-K])(?P<b>\d+)', P['plib_h'])
    errs += e
    pin_of = {int(n.split('_')[2]): (b.group('p'), int(b.group('b'))) for n, b in defs.items()}
    core_lat, core_od = {}, {}
    if re.search(r'^[ \t-]*<<[ \t]*:|(?:^|[ \t:\[{,-])[&*][A-Za-z0-9_]', src['core'], re.M):
        # A merge key, anchor or alias can change what a setting resolves to
        # without changing the text core_value reads; MCC emits none.
        errs.append('core.yml: uses a YAML merge key, anchor or alias; check it by hand')
    for pin, name in re.findall(r'BSP_PIN_(\d+)_FUNCTION_NAME:%s(?:.*\n){0,6}?\s+value: (DIO_EN_\d+)\n' % YAML_EOL,
                                src['core']):
        core_lat[int(name.split('_')[-1])] = core_value(src['core'], 'BSP_PIN_%s_LAT' % pin)
        core_od[int(name.split('_')[-1])] = core_value(src['core'], 'BSP_PIN_%s_OD' % pin)
    defs, e = macro_values(src['btl'], r'SYS_PORT_[A-K]_(?:TRIS|LAT|ODC)', r'0x(?P<v>[0-9A-Fa-f]+)[uUlL]*', P['btl'])
    errs += e
    btl = {n[len('SYS_PORT_'):]: int(b.group('v'), 16) for n, b in defs.items()}

    enables = []
    for dio, en_dio, bit, inv in rows:
        port, bit = en_port.get(int(en_dio)), int(bit)
        # (dio, name, port, bit, off, active): `off` is the level that DISABLES the buffer
        enables.append((int(dio), 'DIO%s enable R%s%d' % (dio, port, bit), port, bit,
                        1 if inv == 'true' else 0, 'low' if inv == 'true' else 'high'))
    unknown = sorted(int(en) for _, en, _, _ in rows if en_port.get(int(en)) is None)
    if unknown:                                      # nothing sound to simulate
        return errs + ['%s: no usable DIO_EN_%d_PORT definition' % (P['pins'], n) for n in unknown]
    watch = [(name, port, bit, off) for _, name, port, bit, off, _ in enables]

    for m in re.finditer(r'^[ \t\f\v]*(?:#|%:)[ \t\f\v]*(\w*)(.*)$', strip_comments(src['plib_c']), re.M):
        if m.group(1) != 'include':
            # A conditional can hide the compiled GPIO_Initialize, and a macro can
            # rename a register (`#define ODCAINV ODCEINV`); the generator emits
            # only #include here.
            errs.append('plib_gpio.c: preprocessor directive #%s%s; the check reads the file as written, '
                        'so only #include is allowed' % (m.group(1), m.group(2).rstrip()))
    for m in re.finditer(r'^[ \t\f\v]*(?:#|%%:)[ \t\f\v]*(?:define|undef)[ \t\f\v]+(%s)\b' % REGISTER,
                         strip_comments(src['plib_h']), re.M):
        errs.append('plib_gpio.h: redefines register %s, which GPIO_Initialize writes by name' % m.group(1))
    stmts, shape_errs = statements(src['plib_c'])
    if shape_errs:
        return errs + shape_errs                     # the simulation would not be sound
    # Two starting points: the bootloader's port state (the handoff on a
    # bootloader-linked board) and reset (every pin an input, latch unknown;
    # a standalone image).
    starts = [('bootloader handoff', ({p: btl.get(p + '_TRIS', ALL) for p in PORTS},
                                      {p: btl.get(p + '_LAT', 0) for p in PORTS},
                                      {p: ALL for p in PORTS if p + '_LAT' in btl},
                                      {p: btl.get(p + '_ODC', 0) for p in PORTS})),
              ('from reset', ({}, {}, {}, {}))]
    finals = []
    for label, start in starts:
        final, sim_errs = simulate(stmts, start, watch)
        errs += ['%s: %s' % (label, e) for e in sim_errs]
        finals.append((label, final))

    for dio, name, port, bit, off, active in enables:
        if pin_of.get(dio) != (port, bit):
            errs.append('%s: plib_gpio.h names DIO_EN_%d_PIN %s' % (name, dio, pin_of.get(dio)))
        for label, (tris, lat, known, odc) in finals:
            if (tris.get(port, ALL) >> bit) & 1:
                errs.append('%s: %s: not an output when GPIO_Initialize returns (floats at boot)' % (label, name))
            elif not (known.get(port, 0) >> bit) & 1:
                errs.append('%s: %s: GPIO_Initialize never sets its latch' % (label, name))
            elif ((lat[port] >> bit) & 1) != off:
                errs.append('%s: %s: GPIO_Initialize leaves latch %d, which ENABLES the buffer (active-%s)'
                            % (label, name, (lat[port] >> bit) & 1, active))
            elif off and (odc.get(port, 0) >> bit) & 1:
                errs.append('%s: %s: %s when GPIO_Initialize returns' % (label, name, OPEN_DRAIN))
        want = 'High' if off else ''
        if core_lat.get(dio, UNREADABLE) != want:
            errs.append('%s: core.yml BSP_PIN LAT is %r, expected %r (a regeneration would revert plib_gpio.c)'
                        % (name, core_lat.get(dio), want))
        if off and core_od.get(dio, UNREADABLE) not in ('', "''"):
            errs.append('%s: core.yml BSP_PIN OD is %r (a regeneration would make it open-drain)' % (name, core_od.get(dio)))
        bt, bl = btl.get(port + '_TRIS'), btl.get(port + '_LAT')
        if bt is None or bl is None or (bt >> bit) & 1 or ((bl >> bit) & 1) != off:
            errs.append('%s: the bootloader does not hold it at the disabled level %d' % (name, off))
        bo = btl.get(port + '_ODC')
        if off and (bo is None or (bo >> bit) & 1):
            errs.append('%s: the bootloader leaves it %s' % (name, OPEN_DRAIN if bo is not None
                                                             else 'with no SYS_PORT_%s_ODC defined' % port))
    return errs


def _after(anchor, extra):
    """Mutation: insert `extra` statements right after the `anchor` text."""
    return lambda t: t.replace(anchor, anchor + extra)


def _swap(old, new, count=-1):
    return lambda t: t.replace(old, new, count)


ENABLED = 'an output at its ENABLED level'
SHAPE = 'is not a generator statement shape'
NOT_OUTPUT = 'not an output when GPIO_Initialize returns'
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
    ('open-drain write, decimal', 'plib_c', _swap('ODCASET = 0xcU;', 'ODCASET = 12U;'), SHAPE),
    ('port configuration write, decimal', 'plib_c', _swap('ANSELACLR = 0x20U;', 'ANSELACLR = 32U;'), SHAPE),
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
    # #1632: open-drain, line splicing and macro bodies (#1627 Codex round 7).
    ('open-drain on an active-low enable', 'plib_c', _after('ANSELECLR = 0xf0U;', '\n    ODCESET = 0x1U;'), OPEN_DRAIN),
    ('ODCEINV turns on open-drain', 'plib_c', _after('ANSELECLR = 0xf0U;', '\n    ODCEINV = 0x4U;'), OPEN_DRAIN),
    ('core.yml makes an enable open-drain', 'core',
     _swap('    BSP_PIN_135_MODE:\n',
           "    BSP_PIN_135_OD:\n      attributes:\n        id: BSP_PIN_135_OD\n      children:\n      - children:\n"
           "        - attributes:\n            value: 'True'\n          type: User\n        type: Values\n"
           "      type: String\n    BSP_PIN_135_MODE:\n"), 'core.yml BSP_PIN OD'),
    ('bootloader leaves an enable open-drain', 'btl',
     _swap('#define SYS_PORT_E_ODC          0x0000', '#define SYS_PORT_E_ODC          0x0001'), OPEN_DRAIN),
    ('line splice after a // comment', 'plib_c',
     _swap('    LATD = 0x2080U; /* Initial Latch Value */\n', '    LATD = 0x2080U; // Initial Latch Value \\\n'), NOT_OUTPUT),
    ('line splice, blank after the backslash', 'plib_c',
     _swap('    LATD = 0x2080U; /* Initial Latch Value */\n', '    LATD = 0x2080U; // Initial Latch Value \\ \t\n'), NOT_OUTPUT),
    ('trigraph backslash', 'plib_c',
     _swap('    LATD = 0x2080U; /* Initial Latch Value */\n', '    LATD = 0x2080U; // Initial Latch Value ??/\n'), 'trigraph'),
    ('bootloader latch as an expression', 'btl',
     _swap('#define SYS_PORT_E_LAT          0x0005', '#define SYS_PORT_E_LAT          0x0005 & ~0x1U'), NOT_LITERAL),
    ('bootloader latch defined twice', 'btl',
     _after('#define SYS_PORT_E_LAT          0x0005', '\n#define SYS_PORT_E_LAT          0x0004'), 'defined more than once'),
    ('bootloader latch redefined with %:define', 'btl',
     _after('#define SYS_PORT_E_LAT          0x0005', '\n#undef SYS_PORT_E_LAT\n%:define SYS_PORT_E_LAT 0x0004'),
     'defined more than once'),
    ('bootloader latch redefined after a form feed', 'btl',
     _after('#define SYS_PORT_E_LAT          0x0005', '\n#undef SYS_PORT_E_LAT\n\f#define SYS_PORT_E_LAT 0x0004'),
     'defined more than once'),
    ('trigraph # in the bootloader header', 'btl', _after('#define SYS_PORT_E_LAT          0x0005', '\n??=define X 1'),
     'trigraph'),
    ('stale table row in a comment, live row with a comment', 'table',
     _swap('            { DIO_12_PORT, PORTS_BIT_POS_3, DIO_EN_12_PORT, PORTS_BIT_POS_2, true, false, 0xFF}, \\\n',
           '/* { DIO_12_PORT, PORTS_BIT_POS_3, DIO_EN_12_PORT, \\\n PORTS_BIT_POS_2, true, false, 0xFF}, */ \\\n'
           '            { DIO_12_PORT, PORTS_BIT_POS_3, DIO_EN_12_PORT, PORTS_BIT_POS_2, /* polarity */ false, false, 0xFF}, \\\n'),
     ENABLED),
    ('core.yml OD key with a YAML comment', 'core',
     _swap('    BSP_PIN_135_MODE:\n',
           "    BSP_PIN_135_OD: # RE0\n      attributes:\n        id: BSP_PIN_135_OD\n      children:\n      - children:\n"
           "        - attributes:\n            value: 'True'\n          type: User\n        type: Values\n"
           "      type: String\n    BSP_PIN_135_MODE:\n"), 'core.yml BSP_PIN OD'),
    ('core.yml OD present but unreadable', 'core',
     _swap('    BSP_PIN_135_MODE:\n', "    BSP_PIN_135_OD: {value: 'True'}\n    BSP_PIN_135_MODE:\n"), 'core.yml BSP_PIN OD'),
    ('core.yml OD value continued on the next line', 'core',
     _swap('    BSP_PIN_116_MODE:\n',
           "    BSP_PIN_116_OD:\n      attributes:\n        id: BSP_PIN_116_OD\n      children:\n      - children:\n"
           "        - attributes:\n            value: \n              'True'\n          type: User\n        type: Values\n"
           "      type: String\n    BSP_PIN_116_MODE:\n"), 'core.yml BSP_PIN OD'),
    ('a "/*" in a string hides a bootloader redefinition', 'btl',
     _after('#define SYS_PORT_J_ODC          0x0000',
            '\n#define START_COMMENT "/*"\n#undef SYS_PORT_J_ODC\n#define SYS_PORT_J_ODC 0x0004\n/* end of overrides */'),
     'defined more than once'),
    ('a leading-zero macro collides with channel 12', 'pins',
     _swap('#define DIO_EN_12_PORT GPIO_PORT_E', '#define DIO_EN_12_PORT GPIO_PORT_D\n# define DIO_EN_012_PORT GPIO_PORT_E'),
     ENABLED),
    ('a macro renames an open-drain register', 'plib_c',
     _after('#include "interrupts.h"', '\n#undef ODCAINV\n#define ODCAINV ODCEINV'), 'preprocessor directive'),
    ('the header renames an open-drain register', 'plib_h',
     _after('#define DIO_EN_9_PIN                  GPIO_PIN_RE0', '\n#define ODCAINV ODCEINV'), 'redefines register'),
    ('GPIO_Initialize inside #if 0', 'plib_c',
     _swap('void GPIO_Initialize ( void )\n{', '#if 0\nvoid GPIO_Initialize ( void )\n{'), 'preprocessor directive'),
    ('core.yml YAML merge key', 'core',
     _swap('    BSP_PIN_135_MODE:\n', '    BSP_PIN_135_EXTRA:\n      <<: {value: x}\n    BSP_PIN_135_MODE:\n'), 'merge key'),
    ('enable port as an expression', 'pins', _swap('#define DIO_EN_9_PORT GPIO_PORT_E', '#define DIO_EN_9_PORT GPIO_PORT_E + 1'),
     NOT_LITERAL),
    ('enable pin as an expression', 'plib_h',
     _swap('#define DIO_EN_9_PIN                  GPIO_PIN_RE0', '#define DIO_EN_9_PIN                  GPIO_PIN_RE0 + 1'),
     NOT_LITERAL),
]
# Controls: legal variants of the same constructs, each required to PASS, so
# the checks above refuse the defect and not the construct.
CONTROLS = [
    ('open-drain on an active-high enable (drives low)', 'plib_c', _after('ANSELECLR = 0xf0U;', '\n    ODCESET = 0x80U;')),
    ('a statement split by a line splice', 'plib_c', _swap('    LATD = 0x2080U;', '    LATD = \\\n        0x2080U;')),
    ('comment delimiters inside string literals', 'btl',
     _after('#define SYS_PORT_J_ODC          0x0000', '\n#define NOTE_A "/*"\n#define NOTE_B \'/\'\n#define NOTE_C "//*/"')),
    ('bootloader latch with a suffix and a comment', 'btl',
     lambda t: re.sub(r'^(#define SYS_PORT_E_LAT\s+0x[0-9A-Fa-f]+)[uUlL]*', r'\1U /* RE0, RE2 high */', t, flags=re.M)),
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
    for name, key, mutate in CONTROLS:
        m = dict(src)
        m[key] = mutate(src[key])
        if m[key] == src[key]:
            sys.exit('#1626: control "%s" did not change %s (stale pattern)' % (name, P[key]))
        got = check(m)
        if got:
            sys.exit('#1626: control "%s" FAILED; the check refuses a legal construct:\n%s' % (name, '\n'.join(got)))
    print('#1626: all %d DIO buffers disabled at GPIO_Initialize; %d mutants killed, %d controls pass'
          % (N_DIO, len(MUTANTS), len(CONTROLS)))


if __name__ == '__main__':
    main()
