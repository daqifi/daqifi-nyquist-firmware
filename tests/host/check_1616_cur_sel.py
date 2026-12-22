#!/usr/bin/env python3
"""#1616: the 5.5 V rail's current-limit select (RK6, net +5.5V_CUR_SEL on NQ1)
is driven LOW only while the 5 V rail (PWR_5V_EN, RD0) is on, is released
(input) otherwise, and is never driven high.

On NQ1 (schematic v2.0.0) RK6 low gives the AP2553 an R_LIM of 39 kOhm
(~0.61-0.73 A); released, 239 kOhm (~0.11-0.14 A). Driven high would be out of
the part's specified range. Checks, all read from the sources:

  C1  plib_gpio.c GPIO_Initialize(): RK6 is never made an output, its latch is
      written 0 and never 1, and no open-drain or pull is enabled on it; RD0
      (PWR_5V_EN) is made an output latched 0, so the rail is off when the
      app starts. Every statement naming a port D or K register must be a
      plain `REG = 0x...U` literal write; anything else fails.
  C2  the bootloader's system_config.h: SYS_PORT_K_LAT holds RK6 low (never
      high), with no open-drain or pull on it, and SYS_PORT_D_TRIS/LAT drive
      PWR_5V_EN low, so the bootloader never has the rail on while it holds
      RK6. Each macro body must be ONE hex literal.
  C3  PowerApi.c: Power_SelectRailCurrentLimit() is exactly the reviewed body
      (latch 0 BEFORE output-enable; release then latch 0; no-op unless
      CUR_SEL_Driven). It is named exactly four times: its definition, the
      release right after Power_Init() stores its pointers, and Power_Write()'s
      5 V branch, which must sit in ONE critical section with the latch read:
      rail on THEN select(true); select(false) THEN rail off. None of the three
      functions may contain a preprocessor directive, and each is defined once.
  C4  the per-variant gate: PWR_5V_CUR_SEL_PIN is GPIO_PIN_RK6, the common
      power config carries the flag through, NQ1 passes true and NQ2/NQ3 pass
      false (their RK6 wiring has not been checked).
  C5  nothing else in firmware/src names RK6 or the CUR_SEL pin (by name or
      by a GPIO_PIN cast of its number), the CUR_SEL_Driven flag or the
      helper; names a port K register; passes a port K to a GPIO_Port call; or
      puts an entry on bit 6 of a port K (alias or literal); and core.yml
      leaves package pin 94 (RK6) unassigned, so an MCC regeneration cannot
      start driving it. The 5 V rail enable (RD0) gets the same treatment:
      only Power_Write's three reviewed writes may name a rail writer, no
      file names a port D register (bar three exempt input-capture reads),
      no table entry sits on port D bit 0 (bar the rail's own power-config
      entry), the rail's config fields (EN_5_10V_Ch/Bit) are named only where
      reviewed, and no file passes a port D to a GPIO/SYS_PORT call except
      DIO.h's seven DIO_TIMING_TEST calls, whose masks are runtime DIO-table
      values that the entry check covers. Port arguments may be parenthesised
      or cast.
      Code written to hide a write (token pasting, pointer arithmetic from
      another port) is out of scope.
Then each mutant must fail, with its own expected message.

All parsing runs on a preprocessed copy: backslash-newline joined FIRST, then
comments removed (C translation phases 2 then 3), so a comment ending in a
backslash hides the next line from this check exactly as it does from the
compiler.

Usage: check_1616_cur_sel.py [--self-test]
"""
import functools
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '../..'))
P = {
    'plib_c': 'firmware/src/config/default/peripheral/gpio/plib_gpio.c',
    'btl': 'bootloader/firmware/src/system_config/usbdevice_pic32mz_ef_sk/system_config.h',
    'power_c': 'firmware/src/HAL/Power/PowerApi.c',
    'pins': 'firmware/src/state/board/CommonBoardPinDefs.h',
    'common': 'firmware/src/state/board/CommonBoardConfig.h',
    'nq1': 'firmware/src/state/board/NQ1BoardConfig.c',
    'nq2': 'firmware/src/state/board/NQ2BoardConfig.c',
    'nq3': 'firmware/src/state/board/NQ3BoardConfig.c',
    'core': 'firmware/daqifi.X/daqifi_default/components/core.yml',
}
SCAN_ROOT = 'firmware/src'
# Vendor and generated trees the C5 scan skips. The generated GPIO files are
# C1's subject; plib_gpio.h and sys_ports.h define the RK6 names themselves.
SCAN_SKIP = ('firmware/src/third_party/', 'firmware/src/libraries/',
             'firmware/src/config/default/peripheral/gpio/',
             'firmware/src/config/default/system/ports/')
CUR_SEL_BIT = 6      # RK6
RAIL_BIT = 0         # RD0 = PWR_5V_EN
RK6_PACKAGE_PIN = 94


def read(rel):
    with open(os.path.join(ROOT, rel), encoding='latin-1') as f:   # some vendor-derived sources are not UTF-8
        return f.read()


@functools.lru_cache(maxsize=None)   # the self-test re-checks the same texts many times
def preprocess(text):
    """Join backslash-newlines, then strip comments outside string and char
    literals, in that order (C phases 2 then 3). Comments become a space."""
    t = text.replace('\r\n', '\n').replace('\r', '\n')
    t = re.sub(r'\\\n', '', t)
    out, i, n = [], 0, len(t)
    while i < n:
        c = t[i]
        if c in '"\'':
            j = i + 1
            while j < n and t[j] != c:
                j += 2 if t[j] == '\\' else 1
            out.append(t[i:j + 1])
            i = j + 1
        elif t.startswith('/*', i):
            j = t.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(' ' + '\n' * t.count('\n', i, j))
            i = j
        elif t.startswith('//', i):
            j = t.find('\n', i)
            i = n if j < 0 else j
            out.append(' ')
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def norm(s):
    """Collapse whitespace, and drop it next to punctuation, for exact compares."""
    s = ' '.join(s.split())
    return re.sub(r'\s*([(){};,=!&|<>+\-*/\[\]^~.])\s*', r'\1', s)


def func_body(src, name):
    """Body of `... name(...) {` up to its matching brace, or None."""
    m = re.search(r'\b%s\s*\([^;{)]*\)\s*\{' % re.escape(name), src)
    if not m:
        return None
    depth, i = 1, m.end()
    while i < len(src) and depth:
        depth += {'{': 1, '}': -1}.get(src[i], 0)
        i += 1
    return src[m.end():i - 1] if depth == 0 else None


# ---------------------------------------------------------------- C1
REG_WRITE = re.compile(r'(?P<reg>LAT|TRIS|ODC|CNPU|CNPD|ANSEL|CNEN)(?P<port>[DK])(?P<op>SET|CLR|INV)? = 0x(?P<val>[0-9a-fA-F]+)U')
PORT_TOKEN = re.compile(r'\b(?:LAT|TRIS|ODC|CNPU|CNPD|ANSEL|CNEN|PORT|CNCON|CNSTAT|CNF)[DK](?:SET|CLR|INV|bits)?\b')
# Port D/K statements that are not pin-drive writes and are allowed as-is:
# the change-notice module enable the generator emits, and a dummy port read.
PORT_OTHER = re.compile(r'CNCON([DK])SET = _CNCON\1_[A-Z]+_MASK(?: \| _CNCON\1_[A-Z]+_MASK)*|PORT[DK]')
RK6_TOKEN = re.compile(r'RK6|CUR_SEL|GPIO_Pin|GPIO_Port|PLIB_PORTS')


def check_gpio_init(plib_c):
    errs = []
    body = func_body(preprocess(plib_c), 'GPIO_Initialize')
    if body is None:
        return ['C1 plib_gpio.c: GPIO_Initialize() not found']
    tris = {'D': None, 'K': None}      # None = untouched (reset: all inputs)
    lat = {'D': None, 'K': None}       # None = never written (unknown)
    for raw in body.split(';'):
        s = ' '.join(raw.split())
        if not s:
            continue
        if RK6_TOKEN.search(s):
            errs.append('C1 GPIO_Initialize: %r touches a pin outside the generated register writes' % s)
            continue
        if not PORT_TOKEN.search(s) or PORT_OTHER.fullmatch(s):
            continue
        m = REG_WRITE.fullmatch(s)
        if not m:
            errs.append('C1 GPIO_Initialize: %r names a port D/K register but is not a plain '
                        '`REG = 0x...U` write; check it by hand' % s)
            continue
        reg, port, op, v = m.group('reg'), m.group('port'), m.group('op'), int(m.group('val'), 16)
        bit = CUR_SEL_BIT if port == 'K' else RAIL_BIT
        b = (v >> bit) & 1
        if reg == 'TRIS':
            old = 1 if tris[port] is None else tris[port]
            new = {None: b, 'SET': old | b, 'CLR': old & (1 - b), 'INV': old ^ b}[op]
            tris[port] = new
            if port == 'K' and new == 0:
                errs.append('C1 GPIO_Initialize: %r makes RK6 (CUR_SEL) an output' % s)
        elif reg == 'LAT':
            old = lat[port]
            if op is None:
                new = b
            elif op == 'SET':
                new = 1 if b else old
            elif op == 'CLR':
                new = 0 if b else old
            else:
                new = None if (b and old is None) else ((old or 0) ^ b if b else old)
            lat[port] = new
            if port == 'K' and new != 0 and (b or op is None):
                errs.append('C1 GPIO_Initialize: %r leaves the RK6 (CUR_SEL) latch high or unknown' % s)
            if port == 'D' and new != 0 and (b or op is None):
                errs.append('C1 GPIO_Initialize: %r latches PWR_5V_EN (RD0) high: the rail would start on' % s)
        elif port == 'K' and b and reg in ('ODC', 'CNPU', 'CNPD') and op != 'CLR':
            errs.append('C1 GPIO_Initialize: %r enables %s on RK6 (CUR_SEL): it changes R_LIM or the drive'
                        % (s, {'ODC': 'open-drain', 'CNPU': 'a pull-up', 'CNPD': 'a pull-down'}[reg]))
    if lat['K'] != 0:
        errs.append('C1 GPIO_Initialize: the RK6 (CUR_SEL) latch is never written 0')
    if lat['D'] != 0:
        errs.append('C1 GPIO_Initialize: the PWR_5V_EN (RD0) latch is never written 0: the rail state at start is unknown')
    if tris['D'] != 0:
        errs.append('C1 GPIO_Initialize: PWR_5V_EN (RD0) is not made an output: the rail is not driven off at start')
    return errs


# ---------------------------------------------------------------- C2
def check_bootloader(btl):
    errs, vals = [], {}
    src = preprocess(btl)
    for name in ('K_TRIS', 'K_LAT', 'K_ODC', 'K_CNPU', 'K_CNPD', 'D_TRIS', 'D_LAT', 'D_ODC'):
        bodies = re.findall(r'^[ \t]*#[ \t]*define[ \t]+SYS_PORT_%s\b(.*)$' % name, src, re.M)
        if len(bodies) != 1:
            errs.append('C2 bootloader: SYS_PORT_%s defined %d times, expected once' % (name, len(bodies)))
            continue
        m = re.fullmatch(r'\s*0x([0-9A-Fa-f]+)\s*', bodies[0])
        if not m:
            errs.append('C2 bootloader: SYS_PORT_%s is %r, not a single hex literal; check it by hand'
                        % (name, bodies[0].strip()))
            continue
        vals[name] = int(m.group(1), 16)
    if errs:
        return errs
    k = lambda n: (vals[n] >> CUR_SEL_BIT) & 1
    d = lambda n: (vals[n] >> RAIL_BIT) & 1
    if k('K_LAT'):
        errs.append('C2 bootloader: SYS_PORT_K_LAT drives RK6 (CUR_SEL) high')
    for n, what in (('K_ODC', 'open-drain'), ('K_CNPU', 'a pull-up'), ('K_CNPD', 'a pull-down')):
        if k(n):
            errs.append('C2 bootloader: SYS_PORT_%s enables %s on RK6 (CUR_SEL)' % (n, what))
    if d('D_TRIS') or d('D_LAT') or d('D_ODC'):
        errs.append('C2 bootloader: PWR_5V_EN (RD0) is not driven low: the rail could be on while '
                    'the bootloader holds RK6 (CUR_SEL)')
    return errs


# ---------------------------------------------------------------- C3
HELPER = norm('''
    if (!pConfig->CUR_SEL_Driven) { return; }
    if (high) {
        GPIO_PinClear(pConfig->CUR_SEL_Pin);
        GPIO_PinOutputEnable(pConfig->CUR_SEL_Pin);
    } else {
        GPIO_PinInputEnable(pConfig->CUR_SEL_Pin);
        GPIO_PinClear(pConfig->CUR_SEL_Pin);
    }''')
RAIL_BLOCK = norm('''
    taskENTER_CRITICAL();
    EN_5_10V_Val_Current = ReadGpioPinStateLatched(pConfig->EN_5_10V_Ch, pConfig->EN_5_10V_Bit);
    if (EN_5_10V_Val_Current != pWriteVariables->EN_5_10V_Val) {
        if (pWriteVariables->EN_5_10V_Val) {
            PWR_5V_EN_OutputEnable();
            PWR_5V_EN_Set();
            Power_SelectRailCurrentLimit(true);
        } else {
            Power_SelectRailCurrentLimit(false);
            PWR_5V_EN_Clear();
        }
    }
    taskEXIT_CRITICAL();''')
INIT_HEAD = norm('''
    pConfig = pInitConfig;
    pData = pInitData;
    pWriteVariables = pInitVars;
    Power_SelectRailCurrentLimit(false);''')
CALL = 'Power_SelectRailCurrentLimit'


def check_power(power_c):
    errs = []
    src = preprocess(power_c)
    for name, rx in ((CALL, r'\bstatic\s+void\s+%s\s*\(\s*bool\s+high\s*\)\s*\{' % CALL),
                     ('Power_Init', r'\bvoid\s+Power_Init\s*\([^;{)]*\)\s*\{'),
                     ('Power_Write', r'\bvoid\s+Power_Write\s*\(\s*void\s*\)\s*\{')):
        n = len(re.findall(rx, src))
        if n != 1:
            errs.append('C3 PowerApi.c: expected one definition of %s, found %d' % (name, n))
    if errs:
        return errs
    # Every mention of the helper, not only the ones that look like calls: a
    # call with a parenthesised argument or through a macro alias is still a
    # mention. One definition plus the three reviewed calls.
    n = len(re.findall(r'\b%s\b' % CALL, src))
    if n != 4:
        errs.append('C3 PowerApi.c: %s is named %d times, expected 4 (its definition and '
                    'the three reviewed calls)' % (CALL, n))
    bodies = {name: func_body(src, name) for name in (CALL, 'Power_Init', 'Power_Write')}
    for name, body in bodies.items():
        if body is not None and re.search(r'^[ \t]*#', body, re.M):
            errs.append('C3 PowerApi.c: %s() contains a preprocessor directive; conditional '
                        'compilation can drop the reviewed code' % name)
    if bodies[CALL] is None or norm(bodies[CALL]) != HELPER:
        errs.append('C3 PowerApi.c: %s() is not the reviewed body (latch 0 before output-enable; '
                    'release then latch 0; no-op unless CUR_SEL_Driven)' % CALL)
    if bodies['Power_Init'] is None or not norm(bodies['Power_Init']).startswith(INIT_HEAD):
        errs.append('C3 PowerApi.c: Power_Init() does not release CUR_SEL (%s(false)) right after '
                    'storing its pointers' % CALL)
    if bodies['Power_Write'] is None or RAIL_BLOCK not in norm(bodies['Power_Write']):
        errs.append('C3 PowerApi.c: Power_Write()\'s 5 V rail branch is not, inside one critical '
                    'section: rail on, THEN %s(true); %s(false), THEN rail off' % (CALL, CALL))
    return errs


# ---------------------------------------------------------------- C4
def check_variants(src):
    errs = []
    pins = preprocess(src['pins'])
    if not re.search(r'^[ \t]*#[ \t]*define[ \t]+PWR_5V_CUR_SEL_PIN[ \t]+GPIO_PIN_RK6[ \t]*$', pins, re.M):
        errs.append('C4 CommonBoardPinDefs.h: PWR_5V_CUR_SEL_PIN is not exactly GPIO_PIN_RK6')
    common = norm(preprocess(src['common']))
    if (norm('#define COMMON_POWER_CONFIG(curSelDriven){') not in common
            or norm('.CUR_SEL_Driven=(curSelDriven),.CUR_SEL_Pin=PWR_5V_CUR_SEL_PIN,') not in common):
        errs.append('C4 CommonBoardConfig.h: COMMON_POWER_CONFIG does not carry curSelDriven into '
                    'CUR_SEL_Driven with CUR_SEL_Pin = PWR_5V_CUR_SEL_PIN')
    for key, want in (('nq1', 'true'), ('nq2', 'false'), ('nq3', 'false')):
        got = re.findall(r'\.PowerConfig\s*=\s*COMMON_POWER_CONFIG\s*\(\s*(\w+)\s*\)', preprocess(src[key]))
        if got != [want]:
            errs.append('C4 variant %s: PowerConfig passes %s, expected [%s] (only NQ1\'s RK6 wiring is checked)'
                        % (key.upper(), got, want))
    return errs


# ---------------------------------------------------------------- C5
# What this scan can and cannot see. It reads the C text, not the compiled
# program: it catches the ordinary ways of naming RK6 or a port K (names,
# the generated aliases, casts and bare uses of the pin number, arithmetic on
# a pin name, port-K calls, register tokens incl. bitfields and address-of,
# table entries, redefinition of what the reviewed code calls), but not code
# built to hide it (token pasting such as LAT##p##SET, pointer arithmetic
# from another port's register). Those are not edits a reviewer would let
# through, and this check does not claim to.
ALLOWED = {
    # file -> {token class: count it may hold}. Anything not listed: 0.
    'firmware/src/state/board/CommonBoardPinDefs.h': {'pin': 2},     # the #define line
    'firmware/src/state/board/CommonBoardConfig.h': {'pin': 2, 'flag': 1},  # COMMON_POWER_CONFIG
    'firmware/src/HAL/Power/PowerApi.h': {'pin': 1, 'flag': 1, 'railcfg': 2},  # the fields
    # the helper and its calls; the rail's three writes in Power_Write
    # (railcfg: the one latch read inside Power_Write's critical section)
    'firmware/src/HAL/Power/PowerApi.c': {'pin': 4, 'flag': 1, 'helper': 4, 'rail': 3, 'railcfg': 2},
    # DIO_TIMING_TEST's port-D calls, whose masks are runtime DIO-table values
    'firmware/src/HAL/DIO.h': {'dcall': 7},
}
# Exact text that may name a port K/D register or a port D bit-0 entry, each
# removed (exactly the stated number of times, and it must be there) before
# counting, so the allowance cannot be traded for a write.
EXEMPT_TEXT = {
    'firmware/src/services/SCPI/SCPIInterface.c': [('(TRISK >> 5) & 1', 1)],
    'firmware/src/HAL/UserIC/UserIC.c': [                               # input-capture pin reads
        ('{  0,  0u, &PORTD, 1u,  M_G4 }', 1), ('{  2,  0u, &PORTD, 3u,  M_G2 }', 1),
        ('{  3, 10u, &PORTD, 12u, M_G3 }', 1)],
    'firmware/src/state/board/CommonBoardConfig.h':                     # the rail's own entry
        [('.EN_5_10V_Ch = PWR_5V_EN_PORT, .EN_5_10V_Bit = PORTS_BIT_POS_0', 1)],
}
# Generated headers the scan skips but whose port K aliases it must know.
ALIAS_SOURCES = ('firmware/src/config/default/peripheral/gpio/pin_definitions.h',
                 'firmware/src/config/default/system/ports/sys_ports.h')
BASE_KPORTS = ('GPIO_PORT_K', 'PORT_CHANNEL_K', 'SYS_PORT_K')
BASE_DPORTS = ('GPIO_PORT_D', 'PORT_CHANNEL_D', 'SYS_PORT_D')
RAIL_BIT = 0           # RD0 = PWR_5V_EN
PIN_NUM = r'(?:150|0x96)[uU]?\b'
RD0_NUM = r'(?:48|0x30)[uU]?\b'
# Opening parentheses and casts that may stand in front of a port argument.
ARG_PREFIX = r'(?:\(\s*(?:(?:GPIO_PORT|SYS_PORT|uint32_t|unsigned|int)\s*\)\s*)?)*'
TOKENS = {
    'pin': re.compile(r'\bGPIO_PIN_RK6\b|\bSYS_PORT_PIN_RK6\b|\bPWR_5V_CUR_SEL_PIN\b|\bCUR_SEL_Pin\b'
                      r'|\(\s*(?:GPIO_PIN|SYS_PORT_PIN|uint32_t|unsigned)\s*\)\s*\(?\s*' + PIN_NUM +
                      r'|\b(?:GPIO_Pin|SYS_PORT_Pin|PLIB_PORTS_Pin)\w*\s*\(\s*\(?\s*' + PIN_NUM +
                      r'|\b(?:GPIO_PIN|SYS_PORT_PIN)_R[A-K]\d+\s*[-+]'),
    # The 5 V rail enable (RD0): only Power_Write may switch it, so that the
    # current-limit select always rides with it (#1616 audit r1).
    'rail': re.compile(r'\bPWR_5V_EN_(?:Set|Clear|Toggle|OutputEnable|InputEnable)\b'
                       r'|\bPWR_5V_EN_PIN\b|\bGPIO_PIN_RD0\b|\bSYS_PORT_PIN_RD0\b'
                       r'|\(\s*(?:GPIO_PIN|SYS_PORT_PIN|uint32_t|unsigned)\s*\)\s*\(?\s*' + RD0_NUM +
                       r'|\b(?:GPIO_Pin|SYS_PORT_Pin|PLIB_PORTS_Pin)\w*\s*\(\s*\(?\s*' + RD0_NUM),
    'dreg': re.compile(r'\b(?:LAT|TRIS|ODC|CNPU|CNPD|ANSEL|CNEN|PORT)D(?:SET|CLR|INV|bits)?\b'),
    # The rail's config fields: a generic writer handed these drives RD0.
    'railcfg': re.compile(r'\bEN_5_10V_(?:Ch|Bit)\b'),
    'dcall': None,                                   # built per run: needs the D port aliases
    'flag': re.compile(r'\bCUR_SEL_Driven\b'),
    'helper': re.compile(r'\bPower_SelectRailCurrentLimit\b'),
    'kreg': re.compile(r'\b(?:LAT|TRIS|ODC|CNPU|CNPD|ANSEL|CNEN|PORT)K(?:SET|CLR|INV|bits)?\b'),
    'kcall': None,                                   # built per run: needs the K port aliases
}
TOKEN_WHAT = {'pin': 'names the RK6/CUR_SEL pin', 'flag': 'names CUR_SEL_Driven',
              'helper': 'names Power_SelectRailCurrentLimit',
              'kreg': 'names a port K register', 'kcall': 'passes a port K to a port call',
              'rail': 'names a 5 V rail-enable (RD0) writer', 'dreg': 'names a port D register',
              'railcfg': "names the rail's config fields (EN_5_10V_Ch/Bit)",
              'dcall': 'passes a port D to a port call'}
# What the reviewed code calls: redefining any of these where it is compiled
# would change it without touching its text.
REVIEWED_NAMES = ('GPIO_PinClear', 'GPIO_PinOutputEnable', 'GPIO_PinInputEnable', 'GPIO_PinSet',
                  'taskENTER_CRITICAL', 'taskEXIT_CRITICAL', 'ReadGpioPinStateLatched',
                  'PWR_5V_EN_OutputEnable', 'PWR_5V_EN_Set', 'PWR_5V_EN_Clear',
                  'Power_SelectRailCurrentLimit', 'CUR_SEL_Driven', 'CUR_SEL_Pin', 'pConfig',
                  'PWR_5V_CUR_SEL_PIN', 'GPIO_PIN_RK6', 'COMMON_POWER_CONFIG', 'true', 'false')
NO_REDEFINE_IN = ('firmware/src/HAL/Power/PowerApi.c', 'firmware/src/HAL/Power/PowerApi.h',
                  'firmware/src/state/board/CommonBoardPinDefs.h',
                  'firmware/src/state/board/CommonBoardConfig.h')


def strip_strings(src):
    """Blank string and char literals: a name inside a LOG format is not a use."""
    return re.sub(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', '""', src)


def port_aliases(texts, base, index):
    """Every name #defined (directly or through another alias) as one port."""
    known = set(base) | {r'\(\s*(?:GPIO_PORT|SYS_PORT)\s*\)\s*%d[uU]?' % index}
    defs = []
    for text in texts:
        defs += re.findall(r'^[ \t]*#[ \t]*define[ \t]+(\w+)[ \t]+\(?\s*(\w+)\s*\)?[ \t]*$',
                           preprocess(text), re.M)
    grew = True
    while grew:
        grew = False
        for name, val in defs:
            if val in known and name not in known:
                known.add(name)
                grew = True
    return sorted(known)


def scan_tree(files, alias_texts=()):
    errs = []
    texts = list(files.values()) + list(alias_texts)
    def alt(names):
        return '|'.join(k if k.startswith('\\(') else re.escape(k) for k in names)
    kalt = alt(port_aliases(texts, BASE_KPORTS, 9))
    dalt = alt(port_aliases(texts, BASE_DPORTS, 3))
    call = r'\b(?:GPIO_Port|SYS_PORT_|PLIB_PORTS_)\w*\s*\(\s*(?:\w+\s*,\s*)?' + ARG_PREFIX
    tokens = dict(TOKENS)
    tokens['kcall'] = re.compile(call + r'(?:%s)(?!\w)' % kalt)
    tokens['dcall'] = re.compile(call + r'(?:%s)(?!\w)' % dalt)
    def entry(a):
        tail = r'(?!\w)[\s)]*,\s*' + ARG_PREFIX + r'(?:PORTS_BIT_POS_)?(\d+)[uU]?\b'
        return [re.compile(ARG_PREFIX + r'(?:%s)' % a + tail),
                re.compile(r'=\s*' + ARG_PREFIX + r'(?:%s)(?!\w)[\s)]*,\s*\.\w+\s*=\s*' % a
                           + ARG_PREFIX + r'(?:PORTS_BIT_POS_)?(\d+)[uU]?\b')]
    kbit = entry(kalt)
    dbit = entry(dalt)
    redefine = re.compile(r'^[ \t]*#[ \t]*(?:define|undef)[ \t]+(%s)\b' % '|'.join(REVIEWED_NAMES), re.M)
    for rel, text in sorted(files.items()):
        src = strip_strings(preprocess(text))
        for exempt, times in EXEMPT_TEXT.get(rel, []):
            if src.count(exempt) != times:
                errs.append('C5 %s: expected the exempt text %r exactly %d time(s)' % (rel, exempt, times))
            src = src.replace(exempt, ' ')
        allowed = ALLOWED.get(rel, {})
        for cls, rx in tokens.items():
            n = len(rx.findall(src))
            if n != allowed.get(cls, 0):
                errs.append('C5 %s: %s %d times, expected %d; only Power_SelectRailCurrentLimit '
                            'may drive RK6' % (rel, TOKEN_WHAT[cls], n, allowed.get(cls, 0)))
        for rx in kbit:
            for b in rx.findall(src):
                if int(b) == CUR_SEL_BIT:
                    errs.append('C5 %s: an entry puts port K bit %s (RK6) under another driver' % (rel, b))
        for rx in dbit:
            for b in rx.findall(src):
                if int(b) == RAIL_BIT:
                    errs.append('C5 %s: an entry puts port D bit %s (the 5 V rail enable) under '
                                'another driver' % (rel, b))
        if rel in NO_REDEFINE_IN:
            for name in redefine.findall(src):
                if not (rel == P['pins'] and name == 'PWR_5V_CUR_SEL_PIN') and \
                        not (rel == P['common'] and name == 'COMMON_POWER_CONFIG'):
                    errs.append('C5 %s: #define/#undef of %s, which the reviewed code uses' % (rel, name))
    return errs

def check_core(core):
    m = re.search(r'BSP_PIN_%d_FUNCTION_TYPE:\n(?:.*\n){0,6}?\s+value: (.*)\n' % RK6_PACKAGE_PIN, core)
    names = re.search(r'BSP_PIN_%d_FUNCTION_NAME:' % RK6_PACKAGE_PIN, core)
    if not m or m.group(1).strip() not in ("''", '') or names:
        return ['C5 core.yml: package pin %d (RK6) is assigned in MCC; a regeneration would configure '
                'it outside Power_SelectRailCurrentLimit' % RK6_PACKAGE_PIN]
    return []


# ---------------------------------------------------------------- driver
def load():
    src = {k: read(v) for k, v in P.items()}
    files = {}
    for d, _, names in os.walk(os.path.join(ROOT, SCAN_ROOT)):
        for nm in names:
            if nm.endswith(('.c', '.h')):
                rel = os.path.relpath(os.path.join(d, nm), ROOT).replace(os.sep, '/')
                if not rel.startswith(SCAN_SKIP):
                    files[rel] = read(rel)
    return src, files


def check(src, files, alias_texts=None):
    files = dict(files)
    if alias_texts is None:
        alias_texts = [read(rel) for rel in ALIAS_SOURCES]
    for key in ('pins', 'common', 'nq1', 'nq2', 'nq3', 'power_c'):
        files[P[key]] = src[key]           # mutants edit `src`; keep the scan in step
    return (check_gpio_init(src['plib_c']) + check_bootloader(src['btl']) + check_power(src['power_c'])
            + check_variants(src) + scan_tree(files, alias_texts) + check_core(src['core']))


def _swap(old, new, count=1):
    def f(t):
        t2 = t.replace('\r\n', '\n')
        if old not in t2:
            raise KeyError('mutant anchor not found: %r' % old)
        return t2.replace(old, new, count)
    return f


def _after(anchor, extra):
    return _swap(anchor, anchor + extra)


RK6_OUT = 'makes RK6 (CUR_SEL) an output'
HELPER_MSG = 'is not the reviewed body'
RAIL_MSG = "5 V rail branch is not"
MUTANTS = [
    # C1: GPIO_Initialize
    ('GPIO_Initialize makes RK6 an output', 'plib_c', _swap('TRISKCLR = 0xbfU;', 'TRISKCLR = 0xffU;'), RK6_OUT),
    ('GPIO_Initialize latches RK6 high', 'plib_c', _swap('LATK = 0x37U;', 'LATK = 0x77U;'), 'latch high or unknown'),
    ('LATKSET on RK6', 'plib_c', _after('TRISKCLR = 0xbfU; /* Direction Control */', '\n    LATKSET = 0x40U;'),
     'latch high or unknown'),
    ('open-drain on RK6', 'plib_c', _after('LATK = 0x37U; /* Initial Latch Value */', '\n    ODCKSET = 0x40U;'),
     'open-drain'),
    ('pull-up on RK6', 'plib_c', _after('LATK = 0x37U; /* Initial Latch Value */', '\n    CNPUKSET = 0x40U;'),
     'a pull-up'),
    ('expression in a port K write', 'plib_c', _swap('TRISKCLR = 0xbfU;', 'TRISKCLR = 0xbfU | 0x40U;'),
     'not a plain'),
    ('pin call inside GPIO_Initialize', 'plib_c',
     _after('TRISKCLR = 0xbfU; /* Direction Control */', '\n    GPIO_PinOutputEnable(GPIO_PIN_RK6);'),
     'outside the generated register writes'),
    ('rail latched on at start', 'plib_c', _swap('LATD = 0x2080U;', 'LATD = 0x2081U;'), 'the rail would start on'),
    ('line splice hides the RD0 latch write', 'plib_c',
     _swap('    LATD = 0x2080U; /* Initial Latch Value */', '    // latch \\\n    LATD = 0x2080U; /* Initial Latch Value */'),
     'PWR_5V_EN (RD0) latch is never written 0'),
    ('rail pin left an input', 'plib_c', _swap('TRISDCLR = 0x2285U;', 'TRISDCLR = 0x2284U;'),
     'PWR_5V_EN (RD0) is not made an output'),
    # C2: bootloader
    ('bootloader drives RK6 high', 'btl', _swap('SYS_PORT_K_LAT          0x0031', 'SYS_PORT_K_LAT          0x0071'),
     'drives RK6 (CUR_SEL) high'),
    ('bootloader expression', 'btl', _swap('SYS_PORT_K_LAT          0x0031', 'SYS_PORT_K_LAT          0x0031 | 0x40'),
     'not a single hex literal'),
    ('bootloader rail on', 'btl', _swap('SYS_PORT_D_LAT          0x2280', 'SYS_PORT_D_LAT          0x2281'),
     'PWR_5V_EN (RD0) is not driven low'),
    ('bootloader pull-down on RK6', 'btl', _swap('SYS_PORT_K_CNPD         0x0000', 'SYS_PORT_K_CNPD         0x0040'),
     'a pull-down'),
    # C3: PowerApi.c
    ('helper enables the output before clearing the latch', 'power_c',
     _swap('        GPIO_PinClear(pConfig->CUR_SEL_Pin);         /* latch 0 first (no pin change while input) */\n'
           '        GPIO_PinOutputEnable(pConfig->CUR_SEL_Pin);  /* input -> output-low */',
           '        GPIO_PinOutputEnable(pConfig->CUR_SEL_Pin);\n        GPIO_PinClear(pConfig->CUR_SEL_Pin);'),
     HELPER_MSG),
    ('helper drives the pin high', 'power_c',
     _swap('GPIO_PinClear(pConfig->CUR_SEL_Pin);         /* latch 0 first',
           'GPIO_PinSet(pConfig->CUR_SEL_Pin);         /* latch 0 first'), HELPER_MSG),
    ('helper ignores the variant flag', 'power_c',
     _swap('    if (!pConfig->CUR_SEL_Driven) {\n        return;\n    }\n', ''), HELPER_MSG),
    ('high limit selected before the rail is on', 'power_c',
     _swap('            PWR_5V_EN_Set();\n            Power_SelectRailCurrentLimit(true);',
           '            Power_SelectRailCurrentLimit(true);\n            PWR_5V_EN_Set();'), RAIL_MSG),
    ('rail off before the limit is released', 'power_c',
     _swap('            Power_SelectRailCurrentLimit(false);\n            PWR_5V_EN_Clear();',
           '            PWR_5V_EN_Clear();\n            Power_SelectRailCurrentLimit(false);'), RAIL_MSG),
    ('Power_Init no longer releases', 'power_c',
     _swap('    Power_SelectRailCurrentLimit(false);\n\n    /* Defensive zero-init', '    /* Defensive zero-init'),
     'does not release CUR_SEL'),
    ('release moved to the end of Power_Init', 'power_c',
     lambda t: _swap('    pWriteVariables->EN_3_3V_Val = true;\n}\n',
                     '    pWriteVariables->EN_3_3V_Val = true;\n    Power_SelectRailCurrentLimit(false);\n}\n')(
         _swap('    Power_SelectRailCurrentLimit(false);\n\n    /* Defensive zero-init', '    /* Defensive zero-init')(t)),
     'does not release CUR_SEL'),
    ('a fourth call, argument in parentheses', 'power_c',
     _swap('    pWriteVariables->EN_3_3V_Val = true;\n}\n',
           '    pWriteVariables->EN_3_3V_Val = true;\n    Power_SelectRailCurrentLimit((true));\n}\n'), 'expected 4'),
    ('a call through a macro alias', 'power_c',
     _swap('    pWriteVariables->EN_3_3V_Val = true;\n}\n',
           '    pWriteVariables->EN_3_3V_Val = true;\n#define SEL Power_SelectRailCurrentLimit\n    SEL(true);\n}\n'),
     'expected 4'),
    ('rail branch compiled out by #if 0', 'power_c',
     lambda t: _swap('    taskEXIT_CRITICAL();\n    \n    if (EN_12V_Val_Current',
                     '    taskEXIT_CRITICAL();\n#else\n    PWR_5V_EN_Set();\n#endif\n    \n    if (EN_12V_Val_Current')(
         _swap('    taskENTER_CRITICAL();\n    EN_5_10V_Val_Current', '#if 0\n    taskENTER_CRITICAL();\n    EN_5_10V_Val_Current')(t)),
     'preprocessor directive'),
    ('rail branch outside the critical section', 'power_c',
     _swap('    taskENTER_CRITICAL();\n    EN_5_10V_Val_Current', '    EN_5_10V_Val_Current'), RAIL_MSG),
    ('release hidden by a line splice', 'power_c',
     _swap('            Power_SelectRailCurrentLimit(false);\n            PWR_5V_EN_Clear();',
           '            // release \\\n            Power_SelectRailCurrentLimit(false);\n            PWR_5V_EN_Clear();'),
     'expected 4'),
    # C4: variants
    ('NQ3 drives RK6', 'nq3', _swap('COMMON_POWER_CONFIG(false)', 'COMMON_POWER_CONFIG(true)'), 'variant NQ3'),
    ('NQ1 stops driving RK6', 'nq1', _swap('COMMON_POWER_CONFIG(true)', 'COMMON_POWER_CONFIG(false)'), 'variant NQ1'),
    ('pin define moved', 'pins', _swap('#define PWR_5V_CUR_SEL_PIN GPIO_PIN_RK6', '#define PWR_5V_CUR_SEL_PIN GPIO_PIN_RK7'),
     'not exactly GPIO_PIN_RK6'),
    ('flag dropped from the common config', 'common',
     _swap('.CUR_SEL_Driven = (curSelDriven), ', '.CUR_SEL_Driven = true, '), 'does not carry curSelDriven'),
    # C5: the rest of the tree
    ('another writer drives RK6', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PinSet(GPIO_PIN_RK6); }\n', 'names the RK6/CUR_SEL pin'),
    ('the pin by number', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PinSet((GPIO_PIN)150U); }\n', 'names the RK6/CUR_SEL pin'),
    ('a port-K call with the port literal', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortSet(GPIO_PORT_K, 0x40U); GPIO_PortOutputEnable(GPIO_PORT_K, 0x40U); }\n',
     'passes a port K'),
    ('a port-K call through a port alias', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortWrite(DIO_EN_5_PORT, 1u<<6, 1u<<6); }\n', 'passes a port K'),
    ('direct LATK write elsewhere', 'files:firmware/src/HAL/DIO.c',
     lambda t: t + '\nvoid y(void) { LATKSET = 0x40U; }\n', 'names a port K register'),
    ('a LATK bitfield word write', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { LATKbits.w = 0x40U; }\n', 'names a port K register'),
    ('a pointer to LATKSET', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { volatile uint32_t *p = &LATKSET; *p = 0x40U; }\n', 'names a port K register'),
    ('a DIO enable moved onto RK6', 'common',
     _swap('DIO_EN_5_PORT, PORTS_BIT_POS_7,', 'DIO_EN_5_PORT, PORTS_BIT_POS_6,'), 'under another driver'),
    ('a table entry with the port literal', 'common',
     _swap('DIO_EN_5_PORT, PORTS_BIT_POS_7,', 'GPIO_PORT_K, PORTS_BIT_POS_6,'), 'under another driver'),
    ('a table entry with a bare bit number', 'common',
     _swap('DIO_EN_5_PORT, PORTS_BIT_POS_7,', 'DIO_EN_5_PORT, 6,'), 'under another driver'),
    ('NQ3 overrides the flag after the macro', 'nq3',
     _swap('COMMON_POWER_CONFIG(false),', 'COMMON_POWER_CONFIG(false), .PowerConfig.CUR_SEL_Driven = true,'),
     'names CUR_SEL_Driven'),
    # C5, review round 2: aliases that already exist or compile as-is
    ('the generated PORT_CHANNEL_K alias', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortSet(PORT_CHANNEL_K, 0x40U); }\n', 'passes a port K'),
    ('the SYS_PORT layer on port K', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { SYS_PORT_Set(SYS_PORT_K, 0x40U); }\n', 'passes a port K'),
    ('a SYS_PORT_PIN cast of the pin number', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { SYS_PORT_PinSet((SYS_PORT_PIN)150); }\n', 'names the RK6/CUR_SEL pin'),
    ('the bare pin number', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PinSet(150U); }\n', 'names the RK6/CUR_SEL pin'),
    ('arithmetic on a neighbouring pin name', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PinSet(GPIO_PIN_RK7 - 1U); }\n', 'names the RK6/CUR_SEL pin'),
    ('a GPIO_PORT cast of port K', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortSet((GPIO_PORT)9, 0x40U); }\n', 'passes a port K'),
    ('a port K alias defined in another header', 'files:firmware/src/state/board/NQ1BoardConfig.h',
     lambda t: t + '\n#define DIO_EN_X_PORT GPIO_PORT_K\nstatic const int x[] = { DIO_EN_X_PORT, PORTS_BIT_POS_6 };\n',
     'under another driver'),
    ('the SCPI TRISK allowance traded for a write', 'files:firmware/src/services/SCPI/SCPIInterface.c',
     lambda t: t.replace('(TRISK >> 5) & 1', '(TRISKCLR = 0x40U)', 1), 'exempt text'),
    ('GPIO_PinClear redefined in PowerApi.c', 'power_c',
     lambda t: '#define GPIO_PinClear GPIO_PinSet\n' + t, '#define/#undef of GPIO_PinClear'),
    ('the critical section defined away', 'power_c',
     lambda t: '#undef taskENTER_CRITICAL\n#define taskENTER_CRITICAL()\n' + t, 'taskENTER_CRITICAL'),
    # C5, Codex audit r1: a second rail writer, and prefixed port arguments
    ('a second rail-on in Power_Init', 'power_c',
     _swap('    PWR_3_3V_EN_Set();', '    PWR_5V_EN_Set();\n    PWR_3_3V_EN_Set();'), 'rail-enable (RD0) writer'),
    ('rail-on ahead of the critical section', 'power_c',
     _swap('    taskENTER_CRITICAL();\n    EN_5_10V_Val_Current',
           '    if (pWriteVariables->EN_5_10V_Val) { PWR_5V_EN_Set(); }\n    taskENTER_CRITICAL();\n    EN_5_10V_Val_Current'),
     'rail-enable (RD0) writer'),
    ('the rail pin elsewhere', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PinSet(GPIO_PIN_RD0); }\n', 'rail-enable (RD0) writer'),
    ('the rail pin by number', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PinSet((GPIO_PIN)48U); }\n', 'rail-enable (RD0) writer'),
    ('a port D register write', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { LATDSET = 1U; }\n', 'names a port D register'),
    ('a port D call with a literal rail mask', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortSet(GPIO_PORT_D, 0x1U); }\n', 'passes a port D to a port call'),
    ('a port D call with a shifted literal mask', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortSet((GPIO_PORT_D), 1U << 0); }\n', 'passes a port D to a port call'),
    ('a DIO enable moved onto RD0', 'common',
     _swap('DIO_EN_4_PORT, PORTS_BIT_POS_7', 'DIO_EN_4_PORT, PORTS_BIT_POS_0'), 'port D bit 0'),
    ('a parenthesised port K argument', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortSet((GPIO_PORT_K), 0x40U); }\n', 'passes a port K'),
    ('a cast port K argument', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortOutputEnable((GPIO_PORT)GPIO_PORT_K, 0x40U); }\n',
     'passes a port K'),
    ('a parenthesised port K table entry', 'common',
     _swap('DIO_EN_5_PORT, PORTS_BIT_POS_7,', '(GPIO_PORT_K), PORTS_BIT_POS_6,'), 'under another driver'),
    # C5, review round 3
    ('a rail write through the config fields', 'power_c',
     _swap('    PWR_3_3V_EN_Set();', '    GPIO_PortSet(pConfig->EN_5_10V_Ch, 1U << pConfig->EN_5_10V_Bit);\n    PWR_3_3V_EN_Set();'),
     "names the rail's config fields"),
    ('a rail write through the board config elsewhere', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortSet(gpBoardConfig->PowerConfig.EN_5_10V_Ch, 1U); }\n',
     "names the rail's config fields"),
    ('a port D call with an OR mask', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\nvoid x(void) { GPIO_PortSet(GPIO_PORT_D, 2U | 1U); }\n', 'passes a port D'),
    ('a port D call with a macro mask', 'files:firmware/src/app_freertos.c',
     lambda t: t + '\n#define RAIL_MASK 0x1U\nvoid x(void) { GPIO_PortSet(GPIO_PORT_D, RAIL_MASK); }\n',
     'passes a port D'),
    ('the UserIC PORTD exemption traded for a write', 'files:firmware/src/HAL/UserIC/UserIC.c',
     lambda t: t.replace('{  3, 10u, &PORTD, 12u, M_G3 }', '{  3, 10u, &PORTE, 12u, M_G3 }', 1)
               + '\nvoid x(void) { volatile uint32_t *p = &PORTD, *q = 0; *p = 1U; }\n',
     'exempt text'),
    ('MCC assigns pin 94', 'core',
     lambda t: re.sub(r"(BSP_PIN_94_FUNCTION_TYPE:\n(?:.*\n){0,6}?\s+value: )''", r'\1GPIO', t, count=1),
     'package pin 94'),
]


def self_test(src, files):
    bad = 0
    base = check(src, files)
    if base:
        print('BASELINE FAILS (fix before trusting the mutants):\n  ' + '\n  '.join(base))
        return 1
    for name, key, mut, expect in MUTANTS:
        s, f = dict(src), dict(files)
        try:
            if key.startswith('files:'):
                rel = key[6:]
                f[rel] = mut(f[rel])
            else:
                s[key] = mut(s[key])
                if s[key] == src[key].replace('\r\n', '\n') and key != 'core':
                    raise KeyError('mutation changed nothing')
                if key == 'core' and s[key] == src[key]:
                    raise KeyError('mutation changed nothing')
        except KeyError as e:
            print('MUTANT NOT APPLIED  %s: %s' % (name, e))
            bad += 1
            continue
        errs = check(s, f)
        if not any(expect in e for e in errs):
            print('MUTANT SURVIVED  %s (expected %r; got %s)' % (name, expect, errs or 'PASS'))
            bad += 1
    print('%d/%d mutants killed' % (len(MUTANTS) - bad, len(MUTANTS)))
    return 1 if bad else 0


def main():
    src, files = load()
    if '--self-test' in sys.argv[1:]:
        return self_test(src, files)
    errs = check(src, files)
    if errs:
        print('check_1616_cur_sel: FAIL\n  ' + '\n  '.join(errs))
        return 1
    print('check_1616_cur_sel: OK (RK6 released at init, driven low only while the 5 V rail is on, '
          'never high; NQ1 only; %d files scanned)' % len(files))
    return 0


if __name__ == '__main__':
    sys.exit(main())
