#!/usr/bin/env python3
"""#1455: pin the RX (OUT) halt-clear counter and that it is ONLY a counter.

A host CLEAR_FEATURE(ENDPOINT_HALT) on an OUT endpoint reaches the RX branch
of DRV_USBHS_DEVICE_EndpointStallClear (vendored USBHS driver). Before #1455
nothing counted it: UsbHostHaltClears (fw#1361) counts the TX branch only.
The driver cannot be compiled on the host, so this checks the real sources:

  R1  the RX branch (the `else` of `if(direction == ... DEVICE_TO_HOST)`)
      increments gDrvUsbhsRxHaltClearCount exactly once;
  R2  ... and is otherwise the vendor path, UNCHANGED: exactly one
      PLIB_USBHS_DeviceRxEndpointStallDisable(usbID, endpoint) call, and the
      branch has no other statement (no keepIrps, no flush, no other write);
  R3  the TX branch does not touch the RX counter, and the RX branch does not
      touch the TX counter (no swapped counters);
  R4  gDrvUsbhsRxHaltClearCount has exactly one writer in firmware/src (the
      increment) besides its zero-initialised file-scope definition, and is
      declared extern in drv_usbhs.h;
  R5  UsbCdc_GetHostRxHaltClears returns gDrvUsbhsRxHaltClearCount;
  R6  the function that prints `UsbHostHaltClears=` (SYST:STR:STATS?) also
      prints `UsbHostRxHaltClears=` from UsbCdc_GetHostRxHaltClears().

Comments are stripped first (check_1427's lexer) so a check never passes on
its own documentation.

    python3 check_1455_rx_halt_clear_wiring.py
    python3 check_1455_rx_halt_clear_wiring.py --self-test

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                           function_span)

FW = os.path.join(HERE, '..', '..', 'firmware', 'src')
USBHS = os.path.join(FW, 'config', 'default', 'driver', 'usb', 'usbhs')
DRV_C = os.path.join(USBHS, 'src', 'drv_usbhs_device.c')
DRV_H = os.path.join(USBHS, 'drv_usbhs.h')
CDC_C = os.path.join(FW, 'services', 'UsbCdc', 'UsbCdc.c')
SCPI_C = os.path.join(FW, 'services', 'SCPI', 'SCPIInterface.c')
EXCLUDE = ('third_party', 'libraries')

RX = 'gDrvUsbhsRxHaltClearCount'
TX = 'gDrvUsbhsTxHaltClearCount'
INC_RX = re.compile(r'\b%s\s*\+\+\s*;|\+\+\s*%s\s*;' % (RX, RX))
WRITE_RX = re.compile(r'\b%s\s*(?:\+\+|--|[-+*/|&^]?=(?!=))|(?:\+\+|--)\s*%s\b'
                      % (RX, RX))
STALL_DISABLE = re.compile(
    r'\bPLIB_USBHS_DeviceRxEndpointStallDisable\s*\(\s*usbID\s*,\s*endpoint\s*\)\s*;')
DEFN = re.compile(r'^\s*volatile\s+uint32_t\s+%s\s*=\s*0U?\s*;' % RX, re.M)
EXTERN = re.compile(r'\bextern\s+volatile\s+uint32_t\s+%s\s*;' % RX)


def read(path):
    with open(path, encoding='utf-8', errors='replace', newline='') as f:
        return f.read()


def block_after(code, pos):
    """(start, end) of the {...} block whose '{' is the first after pos."""
    i = code.find('{', pos)
    if i < 0:
        return None
    depth, j = 1, i + 1
    while j < len(code) and depth:
        if code[j] == '{':
            depth += 1
        elif code[j] == '}':
            depth -= 1
        j += 1
    return i + 1, j - 1


def branches(drv):
    """(tx_text, rx_text) of EndpointStallClear's direction if/else, or None."""
    span = function_span(drv, 'DRV_USBHS_DEVICE_EndpointStallClear')
    if span is None:
        return None
    body = drv[span[0]:span[1]]
    m = re.search(r'if\s*\(\s*direction\s*==\s*\(\s*int32_t\s*\)\s*'
                  r'USB_DATA_DIRECTION_DEVICE_TO_HOST\s*\)', body)
    if not m:
        return None
    tx = block_after(body, m.end())
    if tx is None:
        return None
    rest = body[tx[1] + 1:]
    e = re.match(r'\s*else\s*\{', rest)
    if not e:
        return None
    rx = block_after(rest, e.start())
    return body[tx[0]:tx[1]], rest[rx[0]:rx[1]]


def check(drv, drv_h, cdc, scpi, others):
    """drv/drv_h/cdc/scpi: comment-stripped texts. others: {path: stripped
    text} of every other firmware/src file. Returns a list of findings."""
    out = []
    br = branches(drv)
    if br is None:
        return ['R1: cannot find the direction if/else in '
                'DRV_USBHS_DEVICE_EndpointStallClear']
    tx, rx = br
    if len(INC_RX.findall(rx)) != 1:
        out.append('R1: the RX branch must increment %s exactly once (found %d)'
                   % (RX, len(INC_RX.findall(rx))))
    if len(STALL_DISABLE.findall(rx)) != 1:
        out.append('R2: the RX branch must call '
                   'PLIB_USBHS_DeviceRxEndpointStallDisable(usbID, endpoint) once')
    residue = STALL_DISABLE.sub('', INC_RX.sub('', rx)).strip()
    if residue:
        out.append('R2: the RX branch has statements besides the counter and '
                   'the vendor stall-disable: %r' % residue[:120])
    if RX in tx:
        out.append('R3: the TX branch touches %s' % RX)
    if TX in rx:
        out.append('R3: the RX branch touches %s' % TX)
    writers = len(WRITE_RX.findall(drv)) - len(DEFN.findall(drv))
    for path, text in others.items():
        if WRITE_RX.search(text):
            out.append('R4: %s writes %s' % (path, RX))
    for text in (drv_h, cdc, scpi):
        if WRITE_RX.search(text):
            out.append('R4: a non-driver file writes %s' % RX)
    if len(DEFN.findall(drv)) != 1:
        out.append('R4: expected one `volatile uint32_t %s = 0U;` definition' % RX)
    if writers != 1:
        out.append('R4: drv_usbhs_device.c writes %s %d times besides its '
                   'definition (want 1)' % (RX, writers))
    if not EXTERN.search(drv_h):
        out.append('R4: drv_usbhs.h does not declare %s extern' % RX)
    g = function_span(cdc, 'UsbCdc_GetHostRxHaltClears')
    if g is None or not re.search(r'\breturn\s+%s\s*;' % RX, cdc[g[0]:g[1]]):
        out.append('R5: UsbCdc_GetHostRxHaltClears does not return %s' % RX)
    pm = re.search(r'"UsbHostHaltClears=', scpi)
    if not pm:
        out.append('R6: no UsbHostHaltClears= line found in SCPIInterface.c')
    else:
        fn = None
        for m in re.finditer(r'\bscpi_result_t\s+(\w+)\s*\([^;{]*\)\s*\{', scpi):
            sp = function_span(scpi, m.group(1))
            if sp and sp[0] <= pm.start() < sp[1]:
                fn = scpi[sp[0]:sp[1]]
                break
        if fn is None or not re.search(
                r'"UsbHostRxHaltClears=%lu\\r\\n"\s*,\s*\(\s*unsigned\s+long\s*\)'
                r'\s*UsbCdc_GetHostRxHaltClears\s*\(\s*\)', fn):
            out.append('R6: the STATS function does not print '
                       'UsbHostRxHaltClears= from UsbCdc_GetHostRxHaltClears()')
    return out


def load():
    drv = strip_comments(read(DRV_C))
    drv_h = strip_comments(read(DRV_H))
    cdc = strip_comments(read(CDC_C))
    scpi = strip_comments(read(SCPI_C))
    skip = {os.path.normpath(p) for p in (DRV_C, DRV_H, CDC_C, SCPI_C)}
    others = {}
    for root, dirs, files in os.walk(FW):
        dirs[:] = [d for d in dirs if d not in EXCLUDE]
        for n in files:
            p = os.path.normpath(os.path.join(root, n))
            if n.endswith(('.c', '.h')) and p not in skip:
                others[os.path.relpath(p, FW)] = strip_comments(read(p))
    return drv, drv_h, cdc, scpi, others


def self_test():
    drv, drv_h, cdc, scpi, others = load()
    base = check(drv, drv_h, cdc, scpi, others)
    ok = [('real sources are wired', base == [], base)]
    rx_inc = re.compile(r'\b%s\s*\+\+\s*;' % RX)

    def mutant(label, want, **kw):
        a = dict(drv=drv, drv_h=drv_h, cdc=cdc, scpi=scpi, others=others)
        a.update(kw)
        got = check(**a)
        ok.append((label, any(f.startswith(want) for f in got), got))

    mutant('counter removed', 'R1', drv=rx_inc.sub('', drv, count=1))
    mutant('counter doubled', 'R1',
           drv=rx_inc.sub('%s++; %s++;' % (RX, RX), drv, count=1))
    mutant('vendor stall-disable removed', 'R2',
           drv=STALL_DISABLE.sub('', drv, count=1))
    mutant('RX branch now keeps its IRPs (behaviour change)', 'R2',
           drv=rx_inc.sub('%s++; keepIrps = true;' % RX, drv, count=1))
    tx_inc = re.compile(r'\b%s\s*\+\+\s*;' % TX)
    swapped = tx_inc.sub('@@TX@@', rx_inc.sub('@@RX@@', drv, count=1), count=1)
    swapped = swapped.replace('@@RX@@', '%s++;' % TX).replace('@@TX@@', '%s++;' % RX)
    mutant('counters swapped', 'R3', drv=swapped)
    mutant('a second writer elsewhere', 'R4',
           others=dict(others, **{'x.c': 'void f(void){ %s = 0; }' % RX}))
    mutant('extern dropped', 'R4', drv_h=EXTERN.sub('', drv_h))
    mutant('getter returns the TX count', 'R5',
           cdc=re.sub(r'return\s+%s\s*;' % RX, 'return %s;' % TX, cdc))
    mutant('STATS prints the TX getter under the RX name', 'R6',
           scpi=scpi.replace('(unsigned long)UsbCdc_GetHostRxHaltClears()',
                             '(unsigned long)UsbCdc_GetHostHaltClears()'))
    mutant('STATS line removed', 'R6',
           scpi=re.sub(r'scpi_printf\(context,\s*"UsbHostRxHaltClears=[^;]*;',
                       '', scpi))
    bad = [(l, g) for l, p, g in ok if not p]
    for l, p, g in ok:
        print('%s  %s' % ('ok  ' if p else 'FAIL', l))
    if bad:
        for l, g in bad:
            print('  %s -> %s' % (l, g))
        print('SELF-TEST FAIL')
        return 1
    print('SELF-TEST PASS')
    return 0


def main():
    if '--self-test' in sys.argv[1:]:
        return self_test()
    findings = check(*load())
    for f in findings:
        print(f)
    if findings:
        return 1
    print('OK: RX halt-clear counter wired, counter only (#1455)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
