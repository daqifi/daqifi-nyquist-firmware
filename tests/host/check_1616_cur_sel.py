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
      CUR_SEL_Driven). It is called exactly three times: as the LAST statement
      of Power_Init() with false, and in Power_Write()'s 5 V branch AFTER
      PWR_5V_EN_Set() with true and BEFORE PWR_5V_EN_Clear() with false.
  C4  the per-variant gate: PWR_5V_CUR_SEL_PIN is GPIO_PIN_RK6, the common
      power config carries the flag through, NQ1 passes true and NQ2/NQ3 pass
      false (their RK6 wiring has not been checked).
  C5  nothing else in firmware/src names RK6 or the CUR_SEL pin, writes a
      port K register directly, or puts a DIO/power table entry on bit 6 of a
      port K macro; and core.yml leaves package pin 94 (RK6) unassigned, so
      an MCC regeneration cannot start driving it.
Then each mutant must fail, with its own expected message.

All parsing runs on a preprocessed copy: backslash-newline joined FIRST, then
comments removed (C translation phases 2 then 3), so a comment ending in a
backslash hides the next line from this check exactly as it does from the
compiler.

Usage: check_1616_cur_sel.py [--self-test]
"""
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
    if (EN_5_10V_Val_Current != pWriteVariables->EN_5_10V_Val) {
        if (pWriteVariables->EN_5_10V_Val) {
            PWR_5V_EN_OutputEnable();
            PWR_5V_EN_Set();
            Power_SelectRailCurrentLimit(true);
        } else {
            Power_SelectRailCurrentLimit(false);
            PWR_5V_EN_Clear();
        }
    }''')
CALL = 'Power_SelectRailCurrentLimit'


def check_power(power_c):
    errs = []
    src = preprocess(power_c)
    defs = re.findall(r'\bstatic\s+void\s+%s\s*\(\s*bool\s+high\s*\)\s*\{' % CALL, src)
    if len(defs) != 1:
        return ['C3 PowerApi.c: expected one `static void %s(bool high)` definition, found %d' % (CALL, len(defs))]
    helper = func_body(src, CALL)
    if helper is None or norm(helper) != HELPER:
        errs.append('C3 PowerApi.c: %s() is not the reviewed body (latch 0 before output-enable; '
                    'release then latch 0; no-op unless CUR_SEL_Driven)' % CALL)
    calls = re.findall(r'\b%s\s*\(([^)]*)\)\s*;' % CALL, src)
    if len(calls) != 3:
        errs.append('C3 PowerApi.c: %s is called %d times, expected exactly 3 '
                    '(Power_Init, and both arms of the 5 V rail branch)' % (CALL, len(calls)))
    init = func_body(src, 'Power_Init')
    if init is None or not norm(init).endswith(norm('%s(false);' % CALL)):
        errs.append('C3 PowerApi.c: Power_Init() does not end by releasing CUR_SEL (%s(false))' % CALL)
    write = func_body(src, 'Power_Write')
    if write is None or RAIL_BLOCK not in norm(write):
        errs.append('C3 PowerApi.c: Power_Write()\'s 5 V rail branch is not: rail on, THEN %s(true); '
                    '%s(false), THEN rail off' % (CALL, CALL))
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
ALLOWED_NAMES = {
    # file -> number of occurrences of the RK6 / CUR_SEL pin names it may hold
    'firmware/src/state/board/CommonBoardPinDefs.h': 2,   # the #define line
    'firmware/src/state/board/CommonBoardConfig.h': 2,    # .CUR_SEL_Pin = PWR_5V_CUR_SEL_PIN
    'firmware/src/HAL/Power/PowerApi.h': 1,
    'firmware/src/HAL/Power/PowerApi.c': 4,               # the helper's four pin calls
}
PIN_NAMES = re.compile(r'\bGPIO_PIN_RK6\b|\bSYS_PORT_PIN_RK6\b|\bPWR_5V_CUR_SEL_PIN\b|\bCUR_SEL_Pin\b')
K_WRITE = re.compile(r'\b(?:LAT|TRIS|ODC|CNPU|CNPD|ANSEL|CNEN)K(?:SET|CLR|INV)?\s*(?:[|&^]?=(?!=))'
                     r'|\b(?:LAT|TRIS|ODC|CNPU|CNPD)Kbits\s*\.\s*\w*6\s*=(?!=)')


def scan_tree(files):
    errs = []
    for rel, text in sorted(files.items()):
        src = preprocess(text)
        n = len(PIN_NAMES.findall(src))
        if n != ALLOWED_NAMES.get(rel, 0):
            errs.append('C5 %s: names the RK6/CUR_SEL pin %d times, expected %d; only '
                        'Power_SelectRailCurrentLimit may drive it' % (rel, n, ALLOWED_NAMES.get(rel, 0)))
        for m in K_WRITE.finditer(src):
            errs.append('C5 %s: writes a port K register directly (%r)' % (rel, m.group(0)))
    pins = preprocess(files.get(P['pins'], ''))
    kports = set(re.findall(r'^[ \t]*#[ \t]*define[ \t]+(\w+)[ \t]+GPIO_PORT_K\b', pins, re.M))
    for rel in (P['common'], P['nq1'], P['nq2'], P['nq3']):
        src = preprocess(files.get(rel, ''))
        for port in kports:
            for b in re.findall(r'\b%s\s*,\s*PORTS_BIT_POS_(\d+)\b' % port, src) + \
                    re.findall(r'=\s*%s\s*,\s*\.\w+\s*=\s*PORTS_BIT_POS_(\d+)\b' % port, src):
                if int(b) == CUR_SEL_BIT:
                    errs.append('C5 %s: a table entry puts %s bit %s (RK6) under another driver' % (rel, port, b))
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


def check(src, files):
    files = dict(files)
    for key in ('pins', 'common', 'nq1', 'nq2', 'nq3', 'power_c'):
        files[P[key]] = src[key]           # mutants edit `src`; keep the scan in step
    return (check_gpio_init(src['plib_c']) + check_bootloader(src['btl']) + check_power(src['power_c'])
            + check_variants(src) + scan_tree(files) + check_core(src['core']))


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
     _swap('    Power_SelectRailCurrentLimit(false);\n}\n\n/* #1485', '}\n\n/* #1485'), 'does not end by releasing'),
    ('a fourth call', 'power_c',
     _swap('    pWriteVariables->EN_3_3V_Val = true;\n', '    pWriteVariables->EN_3_3V_Val = true;\n'
           '    Power_SelectRailCurrentLimit(true);\n'), 'expected exactly 3'),
    ('release hidden by a line splice', 'power_c',
     _swap('            Power_SelectRailCurrentLimit(false);\n            PWR_5V_EN_Clear();',
           '            // release \\\n            Power_SelectRailCurrentLimit(false);\n            PWR_5V_EN_Clear();'),
     RAIL_MSG),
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
    ('direct LATK write elsewhere', 'files:firmware/src/HAL/DIO.c',
     lambda t: t + '\nvoid y(void) { LATKSET = 0x40U; }\n', 'writes a port K register directly'),
    ('a DIO enable moved onto RK6', 'common',
     _swap('DIO_EN_5_PORT, PORTS_BIT_POS_7,', 'DIO_EN_5_PORT, PORTS_BIT_POS_6,'), 'under another driver'),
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
