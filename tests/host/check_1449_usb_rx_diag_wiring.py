#!/usr/bin/env python3
"""#1449: pin the USB receive-path diagnostics, and that they only observe.

The USBHS driver cannot be compiled on the host, so this checks the real
sources (comments stripped with check_1427's lexer):

  D1  the DMA-error branch of F_DRV_USBHS_DEVICE_Tasks_ISR_USBDMA increments
      the RX counter for a HOST_TO_DEVICE channel and the TX counter otherwise,
      then `continue`s, and does nothing else;
  D2  DRV_USBHS_DEVICE_EndpointRxStateGet writes nothing but *state and its
      loop index, and calls only PLIB_USBHS_RxEPStatusGet (in particular not
      PLIB_USBHS_DMAErrorGet or PLIB_USBHS_DMAInterruptGet, which clear what
      they read);
  D3  UsbCdc_GetRxSnapshot calls the getter inside its critical section, on the
      OUT endpoint;
  D4  the counters move where they say: UsbCdc_ProcessState, READ_COMPLETE, and
      a USB_DEVICE_CDC_Read result other than OK;
  D5  SCPI_GetStreamStats prints each field from its own snapshot member.

    python3 check_1449_usb_rx_diag_wiring.py [--self-test]

Exit 0 = wired. Exit 1 = a finding, printed.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                           function_span)
from check_1455_rx_halt_clear_wiring import (DRV_C, CDC_C, SCPI_C,  # noqa: E402
                                              block_after, read)

GETTER = 'DRV_USBHS_DEVICE_EndpointRxStateGet'
FIELDS = (('UsbTaskPasses', 'taskPasses'), ('UsbReadArmed', 'readArmed'),
          ('UsbReadPendingBytes', 'readPendingBytes'),
          ('UsbReadSubmitFails', 'readSubmitFails'),
          ('UsbReadLastResult', 'readLastResult'),
          ('UsbReadsCompleted', 'readsCompleted'),
          ('UsbRxIrpQueued', 'irpQueued'),
          ('UsbRxPacketReady', 'packetReady'),
          ('UsbRxDmaChannels', 'rxDmaInUseMask'),
          ('UsbRxDmaEnabled', 'rxDmaEnabledMask'),
          ('UsbRxDmaRemaining', 'rxDmaRemaining'),
          ('UsbRxDmaErrors', 'rxDmaErrors'),
          ('UsbTxDmaErrors', 'txDmaErrors'))
ERR_BRANCH = (
    'if(hDriver->usbDrvCommonObj.gDrvUSBDMAPool[usbDMAChannel].endpointDir=='
    '(bool)USB_DATA_DIRECTION_HOST_TO_DEVICE){gDrvUsbhsRxDmaErrorCount++;}'
    'else{gDrvUsbhsTxDmaErrorCount++;}continue;')
ASSIGN = re.compile(r'([\w\]\)\.\[>-]+)\s*(?:[-+*/|&^]|<<|>>)?=(?!=)')


def body(code, name):
    sp = function_span(code, name)
    return None if sp is None else code[sp[0]:sp[1]]


def squash(text):
    return re.sub(r'\s+', '', text)


def check(drv, cdc, scpi):
    out = []
    isr = body(drv, 'F_DRV_USBHS_DEVICE_Tasks_ISR_USBDMA') or ''
    m = re.search(r'if\s*\(\s*usbDMAError\s*==\s*true\s*\)', isr)
    blk = block_after(isr, m.end()) if m else None
    if blk is None or squash(isr[blk[0]:blk[1]]) != ERR_BRANCH:
        out.append('D1: the DMA-error branch is not exactly "count by '
                   'direction, continue"')
    get = body(drv, GETTER)
    if get is None:
        out.append('D2: %s not found' % GETTER)
    else:
        inner = get[get.index('{') + 1:] if '{' in get else get
        for lhs in ASSIGN.findall(inner):
            if not re.match(r'(?:state->\w+|ch|hDriver|usbID|regs)\Z', lhs):
                out.append('D2: the getter writes %r' % lhs)
        for fn in re.findall(r'\b([A-Za-z_]\w*)\s*\(', inner):
            if fn not in ('if', 'for', 'PLIB_USBHS_RxEPStatusGet'):
                out.append('D2: the getter calls %s' % fn)
    snap = body(cdc, 'UsbCdc_GetRxSnapshot') or ''
    if not re.search(r'taskENTER_CRITICAL\s*\(\s*\)(?:(?!taskEXIT_CRITICAL).)*'
                     + GETTER + r'\s*\(\s*USBCDC_BULK_OUT_EP\s*,', snap, re.S):
        out.append('D3: the getter is not called for the OUT endpoint inside '
                   'the critical section')
    if 'gUsbTaskPasses++;' not in (body(cdc, 'UsbCdc_ProcessState') or ''):
        out.append('D4: UsbCdc_ProcessState does not count its passes')
    rc = re.search(r'case\s+USB_DEVICE_CDC_EVENT_READ_COMPLETE\s*:', cdc)
    rb = block_after(cdc, rc.end()) if rc else None
    if rb is None or 'UsbCdc_CountEvent(&gUsbReadsCompleted);' not in \
            cdc[rb[0]:rb[1]]:
        out.append('D4: READ_COMPLETE is not counted')
    if ('if(readResult!=USB_DEVICE_CDC_RESULT_OK){gUsbReadSubmitFails++;}'
            not in squash(body(cdc, 'UsbCdc_BeginRead') or '')):
        out.append('D4: a failed read submit is not counted')
    stats = squash(body(scpi, 'SCPI_GetStreamStats') or '')
    for name, member in FIELDS:
        got = re.findall(r'scpi_printf\(context,"%s=[^"]*",([^;]*)\);' % name,
                         stats)
        if len(got) != 1 or not re.search(r'\brx\.%s\b' % member, got[0]):
            out.append('D5: %s is not printed once from rx.%s'
                       % (name, member))
    return out


def load():
    return [strip_comments(read(p)) for p in (DRV_C, CDC_C, SCPI_C)]


def self_test():
    src = load()
    rows = [('the real sources are wired', check(*src), None)]

    def mutant(label, want, which, old, new):
        text = src[which]
        if old not in text:
            rows.append((label, ['mutation did not apply'], want))
            return
        args = list(src)
        args[which] = text.replace(old, new, 1)
        rows.append((label, check(*args), want))

    mutant('counters swapped', 'D1', 0, 'gDrvUsbhsRxDmaErrorCount++;',
           'gDrvUsbhsTxDmaErrorCount++;')
    mutant('the error branch frees the channel (a behaviour change)', 'D1', 0,
           'gDrvUsbhsTxDmaErrorCount++;',
           'gDrvUsbhsTxDmaErrorCount++; hDriver->x.inUse = false;')
    mutant('the getter reads the clearing error accessor', 'D2', 0,
           'state->irpQueued =', 'state->e = PLIB_USBHS_DMAErrorGet(usbID, 1U);'
           ' state->irpQueued =')
    mutant('the getter writes a DMA register', 'D2', 0, 'state->irpQueued =',
           'regs->DMA_CHANNEL[0].DMACOUNT = 0U; state->irpQueued =')
    mutant('the getter is called outside the critical section', 'D3', 1,
           'out->rxDmaErrors = gDrvUsbhsRxDmaErrorCount;',
           'taskEXIT_CRITICAL();')
    mutant('the getter is asked about the IN endpoint', 'D3', 1,
           GETTER + '(USBCDC_BULK_OUT_EP', GETTER + '(USBCDC_BULK_IN_EP')
    mutant('task passes not counted', 'D4', 1, 'gUsbTaskPasses++;', '')
    mutant('completed reads not counted', 'D4', 1,
           'UsbCdc_CountEvent(&gUsbReadsCompleted);', '')
    mutant('submit failures not counted', 'D4', 1, 'gUsbReadSubmitFails++;',
           '')
    mutant('one field prints another member', 'D5', 2, 'rx.rxDmaErrors',
           'rx.txDmaErrors')
    mutant('a field removed', 'D5', 2, '"UsbRxIrpQueued=', '"Gone=')
    bad = 0
    for label, got, want in rows:
        ok = (got == []) if want is None else any(g.startswith(want + ':')
                                                  for g in got)
        bad += not ok
        print('%s  %s%s' % ('ok  ' if ok else 'FAIL', label,
                            '' if ok else ' -> %s' % got))
    print('SELF-TEST %s' % ('FAIL' if bad else 'PASS'))
    return 1 if bad else 0


def main():
    if '--self-test' in sys.argv[1:]:
        return self_test()
    findings = check(*load())
    for f in findings:
        print(f)
    if not findings:
        print('OK: USB receive-path diagnostics wired, observe only (#1449)')
    return 1 if findings else 0


if __name__ == '__main__':
    sys.exit(main())
