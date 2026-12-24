#!/usr/bin/env python3
"""#1657 wiring pins: every attached-card detect poll is counted, and the bus
handover is captured where it must be.

test_1657_detect_stats.c drives the real lDRV_SDSPI_DetectPollDone() and
DRV_SDSPI_GetDetectStats(). It cannot see the detect state machine that calls
them, nor DRV_SPI's transfer start, where the handover is recorded (neither
drv_sdspi.c nor drv_spi.c builds on the host). This reads the real sources,
comments stripped:

  D1  In the attached-card poll (DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND through
      DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT), every
      `cardStatus = DRV_SDSPI_IS_DETACHED;` has a lDRV_SDSPI_DetectPollDone()
      call earlier in the SAME brace block, and there are exactly five of them
      (R1 nonzero, CMD10 error, CID read not started, CID mismatch, CID
      transfer error). A detach path without the call is a failed poll the
      counters never see.
  D2  The CID-match branch (memcmp(...) == 0) counts the poll as good:
      lDRV_SDSPI_DetectPollDone(dObj, 0U). Without it there is no denominator.
  D3  lDRV_SDSPI_DetectPollDone has exactly eight callers: six in that span
      and two in DRV_SDSPI_ReleaseBus (D8). A new caller is a new path that
      needs its own review.
  D4  DRV_SDSPI_CMD_DETECT_CHK_FOR_DETCH arms the capture,
      DRV_SPI_HandoverArm(dObj->spiDrvHandle), inside the block where its
      exclusive-access request succeeded: before the poll's first transfer,
      and only for a poll that will run.
  D1k The kinds, site by site: the calls in the poll span pass, in source
      order, 'R' (R1 nonzero), lDRV_SDSPI_DetectCmdErrorKind(dObj) (CMD10
      error), 'C' (CID read not started), 0U (CID match), 'C' (mismatch),
      'C' (CID transfer error). A swapped kind is a wrong diagnosis.
  D5  DRV_SPI's lDRV_SPI_UpdateTransferSetupAndAssertCS calls
      lDRV_SPI_HandoverNote(dObj, clientObj, transferObj) BEFORE it moves
      lastClientHandle on to the transfer being started (recorded after,
      every poll would read as following itself), and lastTxByte is written
      only in that helper and at init. test_1657_spi_handover runs the helper.
  D6  The helper's capture sets handoverValid only after both values, and
      DRV_SPI_HandoverArm clears handoverValid before it sets handoverArm.
      The capture is skipped for a transfer queued without chip select
      (`!transferObj->noCs`): the SD driver's CS-release clock is never the
      armed command, and taking the capture would credit a command that
      never reached the bus.
  D7  The kinds rest on three per-command flags. All three are cleared at the
      top of DRV_SDSPI_CMD_FRAME_PACKET, before its early exits (the aborted
      transfer refusal and the write-in-doubt resync), so no exit inherits an
      earlier command's flags; cmdNoReply is set only where ncrTries runs out,
      before the error state; cmdR1Read only where the response arrives
      (right before the response-type switch);
      cmdResyncFail only in lDRV_SDSPI_WriteResyncEnd's failure branch, before
      its error state. Exactly one set of each. All three are ALSO cleared in
      CHK_FOR_DETCH before the arm: ReleaseBus can count a poll before its
      CMD10 ever reaches FRAME_PACKET, and must not read the last command's.
  D8  DRV_SDSPI_ReleaseBus, which abandons a poll in flight and restarts
      detection from START_INIT (which reports the card removed), counts that
      poll BEFORE the reset: lDRV_SDSPI_ReleasedCmdKind(dObj) while
      cmdDetectState is CHK_FOR_CMD_SEND, 'C' while it is either CID state.
  D9  A poll is captured only if an SD submit was accepted since it armed:
      CHK_FOR_DETCH clears dObj->detXferAccepted before DRV_SPI_HandoverArm,
      lDRV_SDSPI_DetectPollDone requires it before DRV_SPI_HandoverGet, and
      it is set to true only in the success branch of DRV_SDSPI_SPIWrite,
      SPIRead and SPIWriteRead (drv_sdspi_driver_interface.c), three sets in
      all. Otherwise a refused poll's record is the CS-release clock's, which
      DRV_SDSPI_SPIExclusiveAccess submits directly.
  D10 lDRV_SDSPI_DetectCmdErrorKind reports 'W' for a resync still running
      (cmdState RESYNC_START, _FLUSH, _BUSY_CHECK or _STOP) as well as for
      cmdResyncFail: a resync ReleaseBus cuts short never reaches
      lDRV_SDSPI_WriteResyncEnd, the only place that sets the flag.
  D11 lDRV_SDSPI_ReleasedCmdKind treats CMD10 as completed only when its R1
      was read (cmdR1Read, cleared at arm) AND cmdState is CONFIRM_COMPLETE or
      EXEC_IS_COMPLETE (the last command leaves EXEC_IS_COMPLETE behind until
      the next CommandSend pass), then reports 'R' for a nonzero R1 and 'C'
      for 0x00 as the detect path would; otherwise it defers to
      lDRV_SDSPI_DetectCmdErrorKind. Without it a completed CMD10 reads 'T'.

--self-test first checks the UNMUTATED source passes (the control), then runs
every pin against mutated copies. Each mutant names the pin it targets, and
must fail THAT pin: a mutant killed only by some other pin proves nothing
about its own (a deletion meant to test an ordering is caught by a
presence check instead, and the ordering check could then be removed with
every mutant still killed).
"""
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SD = REPO / 'firmware/src/config/default/driver/sdspi/src/drv_sdspi.c'
SPI = REPO / 'firmware/src/config/default/driver/spi/src/drv_spi.c'
IFACE = REPO / 'firmware/src/config/default/driver/sdspi/src/drv_sdspi_driver_interface.c'

DONE = 'lDRV_SDSPI_DetectPollDone('
DETACH = 'cardStatus = DRV_SDSPI_IS_DETACHED;'
SPAN_START = 'case DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND:'
SPAN_END = 'case DRV_SDSPI_CMD_DETECT_IDLE_STATE:'


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)),
                  text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def enclosing_open(text, pos):
    """Index of the '{' that opens the innermost block containing pos."""
    depth = 0
    for k in range(pos - 1, -1, -1):
        c = text[k]
        if c == '}':
            depth += 1
        elif c == '{':
            if depth == 0:
                return k
            depth -= 1
    return -1


def block(text, start):
    j = text.index('{', start)
    depth = 0
    for k in range(j, len(text)):
        if text[k] == '{':
            depth += 1
        elif text[k] == '}':
            depth -= 1
            if depth == 0:
                return j, k + 1
    return None


def problems(sd, spi):
    out = []
    s = strip_comments(sd)
    p = strip_comments(spi)
    a = s.find(SPAN_START)
    b = s.find(SPAN_END, a)
    if a < 0 or b < 0:
        return ['D1: cannot find the attached-card poll span (%s .. %s)'
                % (SPAN_START, SPAN_END)]
    span = s[a:b]

    # D1
    sites = [m.start() for m in re.finditer(re.escape(DETACH), span)]
    if len(sites) != 5:
        out.append('D1: %d detach sites in the poll span, want exactly 5'
                   % len(sites))
    for pos in sites:
        o = enclosing_open(span, pos)
        if o < 0 or DONE not in span[o:pos]:
            line = span[:pos].count('\n') + s[:a].count('\n') + 1
            out.append('D1: detach at line %d has no %s earlier in its block'
                       % (line, DONE.rstrip('(')))

    # D1k
    want = ["(uint8_t)'R'", 'lDRV_SDSPI_DetectCmdErrorKind(dObj)', "(uint8_t)'C'",
            '0U', "(uint8_t)'C'", "(uint8_t)'C'"]
    got = [re.sub(r'\s+', ' ', g).strip() for g in
           re.findall(r'lDRV_SDSPI_DetectPollDone\(\s*dObj\s*,\s*(.*?)\)\s*;', span)]
    if got != want:
        out.append('D1k: kinds in the poll span are %s, want %s' % (got, want))

    # D2
    m = re.search(r'memcmp\s*\([^;]*?\)\s*==\s*0\s*\)', span)
    if not m:
        out.append('D2: no CID-match branch (memcmp(...) == 0) in the poll span')
    else:
        blk = block(span, m.end())
        good = span[blk[0]:blk[1]] if blk else ''
        if 'lDRV_SDSPI_DetectPollDone(dObj, 0U)' not in good:
            out.append('D2: the CID-match branch does not count a good poll '
                       '(lDRV_SDSPI_DetectPollDone(dObj, 0U))')

    # D3
    calls = [m.start() for m in re.finditer(re.escape(DONE), s)
             if not s[max(0, m.start() - 12):m.start()].rstrip().endswith('void')]
    inside = [c for c in calls if a <= c < b]
    rb = s.find('void DRV_SDSPI_ReleaseBus(SYS_MODULE_OBJ object)')
    rblk = block(s, rb) if rb >= 0 else None
    inrel = [c for c in calls if rblk and rblk[0] <= c < rblk[1]]
    if len(calls) != 8 or len(inside) != 6 or len(inrel) != 2:
        out.append('D3: %d callers of %s (%d in the poll span, %d in ReleaseBus), '
                   'want exactly 8: 6 and 2' % (len(calls), DONE.rstrip('('),
                                               len(inside), len(inrel)))

    # D4
    c = s.find('case DRV_SDSPI_CMD_DETECT_CHK_FOR_DETCH:')
    e = s.find('case DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND:', c)
    arm = 'DRV_SPI_HandoverArm(dObj->spiDrvHandle);'
    if c < 0 or e < 0:
        out.append('D4: cannot find DRV_SDSPI_CMD_DETECT_CHK_FOR_DETCH')
    else:
        case = s[c:e]
        g = re.search(r'if\s*\(\s*DRV_SDSPI_SPIExclusiveAccess\s*\(\s*dObj\s*,\s*true\s*\)'
                      r'\s*==\s*true\s*\)', case)
        blk = block(case, g.end()) if g else None
        if not blk or arm not in case[blk[0]:blk[1]]:
            out.append('D4: %s is not inside the exclusive-access success block '
                       'of CHK_FOR_DETCH' % arm)
        if case.count(arm) != 1 or s.count(arm) != 1:
            out.append('D4: %s must appear exactly once, in CHK_FOR_DETCH' % arm)

    # D5
    sig = 'static void lDRV_SPI_UpdateTransferSetupAndAssertCS('
    i = p.find(sig)
    note = 'lDRV_SPI_HandoverNote(dObj, clientObj, transferObj);'
    hsig = 'static void lDRV_SPI_HandoverNote('
    if i < 0:
        out.append('D5: cannot find %s' % sig)
    else:
        blk = block(p, i)
        f = p[blk[0]:blk[1]]
        h = f.find(note)
        lc = f.find('dObj->lastClientHandle = transferObj->clientHandle;')
        if h < 0 or lc < 0 or h > lc or f.count(note) != 1:
            out.append('D5: the transfer start must call %s once, before '
                       'lastClientHandle moves on (call %d, lastClientHandle %d)'
                       % (note, h, lc))
    k = p.find(hsig)
    helper = ''
    if k < 0:
        out.append('D5: cannot find %s' % hsig)
    else:
        hb = block(p, k)
        helper = p[hb[0]:hb[1]]
        writes = [mm.start() for mm in re.finditer(r'dObj->lastTxByte\s*=', p)]
        inside = [w for w in writes if hb[0] <= w < hb[1]]
        if len(inside) != 2 or len(writes) != 3:
            out.append('D5: lastTxByte must be written only in the helper (twice) '
                       'and at init (%d writes, %d in the helper)'
                       % (len(writes), len(inside)))

    # D6
    h = helper.find('if (clientObj->handoverArm && !transferObj->noCs)')
    if h < 0:
        out.append('D6: the helper does not record the handover, or records it '
                   'for a transfer without chip select')
    else:
        cb = block(helper, h)
        cap = helper[cb[0]:cb[1]] if cb else ''
        v = cap.find('clientObj->handoverValid = true;')
        o1 = cap.find('clientObj->handoverPrevOther =')
        o2 = cap.find('clientObj->handoverPrevLastTx =')
        if v < 0 or o1 < 0 or o2 < 0 or not (o1 < v and o2 < v):
            out.append('D6: handoverValid must be set after both recorded values')
    j = p.find('void DRV_SPI_HandoverArm(const DRV_HANDLE handle)')
    if j < 0:
        out.append('D6: cannot find DRV_SPI_HandoverArm')
    else:
        blk = block(p, j)
        f = p[blk[0]:blk[1]]
        cv = f.find('clientObj->handoverValid = false;')
        sa = f.find('clientObj->handoverArm = true;')
        if cv < 0 or sa < 0 or cv > sa:
            out.append('D6: DRV_SPI_HandoverArm must clear handoverValid before '
                       'setting handoverArm')

    # D7
    fp = s.find('case DRV_SDSPI_CMD_FRAME_PACKET:')
    ab = s.find('DRV_SDSPI_AbortedXferPending(dObj)', fp)
    top = s[fp:ab] if (fp >= 0 and ab > fp) else ''
    for flag in ('cmdNoReply', 'cmdR1Read', 'cmdResyncFail'):
        if not re.search(r'dObj->%s\s*=\s*false\s*;' % flag, top):
            out.append('D7: %s is not cleared at the top of FRAME_PACKET, before '
                       'its early exits' % flag)
        if len(re.findall(r'dObj->%s\s*=\s*true\s*;' % flag, s)) != 1:
            out.append('D7: %s must be set to true in exactly one place' % flag)
    m7 = re.search(r'if\s*\(\s*dObj->ncrTries\s*==\s*0U\s*\)', s)
    br = s[slice(*block(s, m7.end()))] if m7 else ''
    st = br.find('dObj->cmdNoReply = true;')
    er = br.find('dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;')
    if st < 0 or er < 0 or st > er:
        out.append('D7: the NCR-exhausted branch does not set cmdNoReply before '
                   'the error state')
    if not re.search(r'dObj->cmdR1Read\s*=\s*true\s*;\s*'
                     r'switch\s*\(\s*gDrvSDSPICmdTable\[command\]\.responseType\s*\)', s):
        out.append('D7: cmdR1Read is not set where the response arrives (right '
                   'before the response-type switch)')
    we = s.find('static void lDRV_SDSPI_WriteResyncEnd(')
    if we < 0:
        out.append('D7: cannot find lDRV_SDSPI_WriteResyncEnd')
    else:
        wb = block(s, we)
        w = s[wb[0]:wb[1]]
        el = re.search(r'\belse\b', w)
        eb = w[slice(*block(w, el.end()))] if el else ''
        st = eb.find('dObj->cmdResyncFail = true;')
        er = eb.find('dObj->cmdState = DRV_SDSPI_CMD_CONFIRM_EXEC_ERROR;')
        if st < 0 or er < 0 or st > er:
            out.append('D7: the resync failure branch does not set cmdResyncFail '
                       'before its error state')

    if c >= 0 and e >= 0:
        case7 = s[c:e]
        am7 = case7.find(arm)
        for flag in ('cmdNoReply', 'cmdR1Read', 'cmdResyncFail'):
            cl7 = re.search(r'dObj->%s\s*=\s*false\s*;' % flag, case7)
            if not cl7 or am7 < 0 or cl7.start() > am7:
                out.append('D7: CHK_FOR_DETCH must clear %s before it arms' % flag)

    # D10
    ke = s.find('static uint8_t lDRV_SDSPI_DetectCmdErrorKind(')
    kf = s[slice(*block(s, ke))] if ke >= 0 else ''
    rr = re.search(r'const\s+bool\s+resyncRunning\s*=(.*?);', kf, flags=re.S)
    states = sorted(re.findall(r'dObj->cmdState\s*==\s*(DRV_SDSPI_CMD_RESYNC_\w+)',
                               rr.group(1))) if rr else []
    want10 = sorted('DRV_SDSPI_CMD_RESYNC_' + x
                    for x in ('START', 'FLUSH', 'BUSY_CHECK', 'STOP'))
    if states != want10:
        out.append('D10: resyncRunning names %s, want %s' % (states, want10))
    wb10 = re.search(r'if\s*\(\s*dObj->cmdResyncFail\s*\|\|\s*resyncRunning\s*\)'
                     r'\s*\{\s*kind\s*=\s*\(uint8_t\)\'W\'\s*;', kf)
    if not wb10:
        out.append("D10: a running resync does not report 'W'")

    # D11
    rk = s.find('static uint8_t lDRV_SDSPI_ReleasedCmdKind(')
    rkf = s[slice(*block(s, rk))] if rk >= 0 else ''
    cm = re.search(r'const\s+bool\s+completed\s*=\s*dObj->cmdR1Read\s*&&(.*?);', rkf, flags=re.S)
    cst = sorted(re.findall(r'dObj->cmdState\s*==\s*(DRV_SDSPI_CMD_\w+)', cm.group(1))) if cm else []
    if cst != ['DRV_SDSPI_CMD_CONFIRM_COMPLETE', 'DRV_SDSPI_CMD_EXEC_IS_COMPLETE']:
        out.append('D11: a completed CMD10 must need cmdR1Read and CONFIRM_COMPLETE or '
                   'EXEC_IS_COMPLETE (got %s)' % cst)
    if not re.search(r"if\s*\(\s*completed\s*\)\s*\{\s*kind\s*=\s*\(\s*dObj->cmdResponse\.response1\.byte"
                     r"\s*!=\s*0x00U\s*\)\s*\?\s*\(uint8_t\)'R'\s*:\s*\(uint8_t\)'C'\s*;", rkf):
        out.append("D11: a completed CMD10 must read 'R' for a nonzero R1, else 'C'")
    if not re.search(r'else\s*\{\s*kind\s*=\s*lDRV_SDSPI_DetectCmdErrorKind\(\s*dObj\s*\)\s*;', rkf):
        out.append('D11: a CMD10 cut short must defer to lDRV_SDSPI_DetectCmdErrorKind')

    # D8
    if not rblk:
        out.append('D8: cannot find DRV_SDSPI_ReleaseBus')
    else:
        f = s[rblk[0]:rblk[1]]
        kinds = [re.sub(r'\s+', ' ', g).strip() for g in
                 re.findall(r'lDRV_SDSPI_DetectPollDone\(\s*dObj\s*,\s*(.*?)\)\s*;', f)]
        if kinds != ['lDRV_SDSPI_ReleasedCmdKind(dObj)', "(uint8_t)'C'"]:
            out.append('D8: ReleaseBus counts kinds %s, want the command kind then C'
                       % kinds)
        reset = f.find('dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_START_INIT;')
        g1 = re.search(r'if\s*\(\s*dObj->cmdDetectState\s*==\s*'
                       r'DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND\s*\)', f)
        g2 = re.search(r'else\s+if\s*\(\s*\(\s*dObj->cmdDetectState\s*==\s*'
                       r'DRV_SDSPI_CMD_DETECT_CHK_FR_DETACH_RD_CID_DAT\s*\)\s*\|\|\s*'
                       r'\(\s*dObj->cmdDetectState\s*==\s*'
                       r'DRV_SDSPI_CMD_DETECT_CHK_FOR_DETACH_PRCS_CID_DAT\s*\)\s*\)', f)
        b1 = f[slice(*block(f, g1.end()))] if g1 else ''
        b2 = f[slice(*block(f, g2.end()))] if g2 else ''
        if 'lDRV_SDSPI_DetectPollDone(dObj, lDRV_SDSPI_ReleasedCmdKind(dObj));' not in b1:
            out.append('D8: ReleaseBus does not count the command kind while CMD10 runs')
        if "lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');" not in b2:
            out.append('D8: ReleaseBus does not count C while the CID read is due')
        last = max(f.find(DONE), f.rfind(DONE))
        if reset < 0 or not g1 or g1.start() > reset or last > reset:
            out.append('D8: ReleaseBus must count the poll before it resets the '
                       'detect state to START_INIT')

    # D9
    acc_set = r'dObj->detXferAccepted\s*=\s*true\s*;'
    if c >= 0 and e >= 0:
        case = s[c:e]
        cl = re.search(r'dObj->detXferAccepted\s*=\s*false\s*;', case)
        am = case.find(arm)
        if not cl or am < 0 or cl.start() > am:
            out.append('D9: CHK_FOR_DETCH must clear detXferAccepted before it arms')
    pd = s.find('static void lDRV_SDSPI_DetectPollDone(')
    pdf = s[slice(*block(s, pd))] if pd >= 0 else ''
    if not re.search(r'captured\s*=\s*dObj->detXferAccepted\s*&&\s*'
                     r'DRV_SPI_HandoverGet\s*\(', pdf):
        out.append('D9: DetectPollDone does not require detXferAccepted for a capture')
    for fn in ('bool DRV_SDSPI_SPIWrite(', 'bool DRV_SDSPI_SPIRead(',
               'bool DRV_SDSPI_SPIWriteRead('):
        fi = s.find(fn)
        ff = s[slice(*block(s, fi))] if fi >= 0 else ''
        ok = re.search(r'if\s*\(\s*\w+TransferHandle\s*!=\s*'
                       r'DRV_SPI_TRANSFER_HANDLE_INVALID\s*\)', ff)
        okb = ff[slice(*block(ff, ok.end()))] if ok else ''
        if not re.search(acc_set, okb):
            out.append('D9: %s) does not set detXferAccepted in its success branch'
                       % fn.rstrip('('))
    if len(re.findall(acc_set, s)) != 3:
        out.append('D9: detXferAccepted must be set to true in exactly three places '
                   '(%d)' % len(re.findall(acc_set, s)))
    return out


def mutants(sd, spi):
    """(name, pin, sd, spi) -- each must make `pin` report a problem."""
    def m(name, pin, old, new, which='sd'):
        src = sd if which == 'sd' else spi
        assert src.count(old) == 1, 'mutant %s: anchor found %d times' % (name, src.count(old))
        mut = src.replace(old, new)
        return (name, pin, mut if which == 'sd' else sd, mut if which == 'spi' else spi)

    def move(name, pin, line, before, which='sd'):
        """Move `line` (unique) to just before `before` (unique after removal)."""
        src = sd if which == 'sd' else spi
        assert src.count(line) == 1, 'mutant %s: line found %d times' % (name, src.count(line))
        cut = src.replace(line, '')
        assert cut.count(before) == 1, 'mutant %s: target found %d times' % (name, cut.count(before))
        mut = cut.replace(before, line + before)
        return (name, pin, mut if which == 'sd' else sd, mut if which == 'spi' else spi)

    nl = '\n'
    q = "(uint8_t)'"
    cmd_kind = 'lDRV_SDSPI_DetectPollDone(dObj, lDRV_SDSPI_DetectCmdErrorKind(dObj));'
    rel_kind = 'lDRV_SDSPI_DetectPollDone(dObj, lDRV_SDSPI_ReleasedCmdKind(dObj));'
    rel_cmd = ('    if (dObj->cmdDetectState == DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND)' + nl +
               '    {' + nl + '        ' + rel_kind + nl)
    rel_cmd_head = ('    if (dObj->cmdDetectState == DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND)' + nl +
                    '    {' + nl)
    rel_reset = ('    /* Restart detection from scratch when polling resumes. */' + nl +
                 '    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_START_INIT;' + nl)
    rel_comment = ('    /* #1657: a detect poll in flight is abandoned here, and detection restarts' + nl)
    arm_head = ('                if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == true)' + nl +
                '                {' + nl)
    arm_line = '                    DRV_SPI_HandoverArm(dObj->spiDrvHandle);' + nl
    out = [
        # D1 / D1k / D2 / D3 / D4
        m('R1 failure not counted', 'D1',
          nl + "                    lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'R');" + nl, nl),
        m('CMD10 error not counted', 'D1',
          nl + '                ' + cmd_kind + nl, nl),
        m('good poll not counted', 'D2',
          nl + '                    lDRV_SDSPI_DetectPollDone(dObj, 0U);' + nl, nl),
        m('good poll counted as a failure', 'D2',
          '                    lDRV_SDSPI_DetectPollDone(dObj, 0U);',
          "                    lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');"),
        m('R1 site records C', 'D1k', "lDRV_SDSPI_DetectPollDone(dObj, " + q + "R');",
          "lDRV_SDSPI_DetectPollDone(dObj, " + q + "C');"),
        m('CMD10 error recorded as a constant X', 'D1k',
          nl + '                ' + cmd_kind,
          nl + "                lDRV_SDSPI_DetectPollDone(dObj, " + q + "X');"),
        m('arm before the lock is granted', 'D4',
          arm_head + "                    /* #1657: record what the poll's first transfer follows," + nl,
          arm_line.replace('    DRV', 'DRV', 1) + arm_head +
          "                    /* #1657: record what the poll's first transfer follows," + nl),
        m('arm removed', 'D4', arm_line, ''),
        m('extra caller outside the span', 'D3',
          '        case DRV_SDSPI_CMD_DETECT_IDLE_STATE:' + nl,
          '        case DRV_SDSPI_CMD_DETECT_IDLE_STATE:' + nl +
          '            lDRV_SDSPI_DetectPollDone(dObj, 0U);' + nl),
        # D5 / D6 (drv_spi)
        move('note called after lastClientHandle moves on', 'D5',
             '    lDRV_SPI_HandoverNote(dObj, clientObj, transferObj);' + nl,
             '        clientObj->setupChanged = false;' + nl + '    }' + nl, which='spi'),
        m('handover record removed', 'D6',
          '    if (clientObj->handoverArm && !transferObj->noCs)' + nl,
          '    if (false)' + nl, which='spi'),
        m('capture taken for a transfer without chip select', 'D6',
          '    if (clientObj->handoverArm && !transferObj->noCs)' + nl,
          '    if (clientObj->handoverArm)' + nl, which='spi'),
        move('valid set before the values', 'D6',
             '        clientObj->handoverValid = true;' + nl,
             '        clientObj->handoverPrevOther = (transferObj->clientHandle != dObj->lastClientHandle);' + nl,
             which='spi'),
        move('arm sets before it clears', 'D6',
             '    clientObj->handoverArm = true;' + nl,
             '    clientObj->handoverValid = false;' + nl, which='spi'),
        m('lastTxByte also written outside the helper', 'D5',
          '    dObj->lastClientHandle          = DRV_HANDLE_INVALID;' + nl,
          '    dObj->lastClientHandle          = DRV_HANDLE_INVALID;' + nl +
          '    dObj->lastTxByte = 0U;' + nl, which='spi'),
        # D7: per-command flags
        m('no-reply flag not cleared at frame start', 'D7',
          nl + '            dObj->cmdNoReply = false;' + nl, nl),
        m('R1-read flag not cleared at frame start', 'D7',
          nl + '            dObj->cmdR1Read = false;' + nl, nl),
        m('resync flag not cleared at frame start', 'D7',
          nl + '            dObj->cmdResyncFail = false;' + nl, nl),
        m('no-reply flag not cleared at arm', 'D7',
          nl + '                    dObj->cmdNoReply = false;' + nl, nl),
        m('R1-read flag not cleared at arm', 'D7',
          nl + '                    dObj->cmdR1Read = false;' + nl, nl),
        m('resync flag not cleared at arm', 'D7',
          nl + '                    dObj->cmdResyncFail = false;' + nl, nl),
        move('flags cleared at arm after the arm', 'D7',
             '                    dObj->cmdR1Read = false;' + nl,
             '                    dObj->sdState = TASK_STATE_CARD_STATUS;' + nl
             + '                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND;' + nl),
        m('no-reply flag never set', 'D7',
          '                        dObj->cmdNoReply = true;    /* #1657 */' + nl, ''),
        m('no-reply flag set on every R1 byte', 'D7',
          '                    dObj->ncrTries--;' + nl,
          '                    dObj->ncrTries--;' + nl +
          '                    dObj->cmdNoReply = true;' + nl),
        m('R1-read flag never set', 'D7',
          '                dObj->cmdR1Read = true;     /* #1657 */' + nl, ''),
        m('resync flag never set', 'D7',
          '        dObj->cmdResyncFail = true;     /* #1657 */' + nl, ''),
        # D8: ReleaseBus (anchored on its own block, not an earlier call)
        m('abandoned CMD10 not counted at release', 'D8', rel_cmd, rel_cmd_head),
        m('abandoned CMD10 counted as C at release', 'D8', rel_cmd,
          rel_cmd_head + "        lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');" + nl),
        move('release count after the reset', 'D8', rel_reset, rel_comment),
        m('release counts the flag kind, ignoring a completed CMD10', 'D8', rel_cmd,
          rel_cmd_head + '        ' + cmd_kind + nl),
        # D11
        m('a stale completed state counts as this CMD10', 'D11',
          'const bool completed = dObj->cmdR1Read &&', 'const bool completed = true &&'),
        m('only EXEC_IS_COMPLETE counts as completed', 'D11',
          '((dObj->cmdState == DRV_SDSPI_CMD_CONFIRM_COMPLETE) ||', '((false) ||'),
        m('a completed CMD10 with R1 0x00 reads R', 'D11',
          "!= 0x00U) ? (uint8_t)'R' : (uint8_t)'C';", "!= 0x00U) ? (uint8_t)'R' : (uint8_t)'R';"),
        m('a cut-short CMD10 reads a constant X', 'D11',
          nl + '        kind = lDRV_SDSPI_DetectCmdErrorKind(dObj);' + nl,
          nl + "        kind = (uint8_t)'X';" + nl),
        # D9
        m('accepted flag not cleared at arm', 'D9',
          nl + '                    dObj->detXferAccepted = false;' + nl, nl),
        move('accepted flag cleared after the arm', 'D9',
             '                    dObj->detXferAccepted = false;' + nl,
             '                    dObj->sdState = TASK_STATE_CARD_STATUS;' + nl
             + '                    dObj->cmdDetectState = DRV_SDSPI_CMD_DETECT_CHK_FOR_CMD_SEND;' + nl),
        m('capture not gated on an accepted submit', 'D9',
          'const bool captured = dObj->detXferAccepted &&', 'const bool captured = true &&'),
        # D10
        m('a running resync reads as its flags', 'D10',
          'if (dObj->cmdResyncFail || resyncRunning)', 'if (dObj->cmdResyncFail)'),
        m('one resync state missing', 'D10',
          '                               (dObj->cmdState == DRV_SDSPI_CMD_RESYNC_BUSY_CHECK) ||' + nl,
          ''),
    ]
    # a fourth set, in the CS-disabled write (not a poll submit)
    cs = sd.find('bool DRV_SDSPI_SPIWriteWithChipSelectDisabled(')
    ok = sd.find('        isSuccess = true;' + nl, cs)
    assert cs >= 0 and ok > cs, 'mutant anchor: CS-disabled write'
    ok += len('        isSuccess = true;' + nl)
    out.append(('flag set on the CS-disabled write too', 'D9',
                sd[:ok] + '        dObj->detXferAccepted = true;' + nl + sd[ok:], spi))
    # each wrapper's set removed must fail
    acc = '        dObj->detXferAccepted = true;   /* #1657: see drv_sdspi_local.h */' + nl
    pos = [mm.start() for mm in re.finditer(re.escape(acc), sd)]
    assert len(pos) == 3, 'mutant anchor: accepted sets'
    for k, ps in enumerate(pos):
        out.append(('wrapper %d does not set the accepted flag' % (k + 1), 'D9',
                    sd[:ps] + sd[ps + len(acc):], spi))
    # an extra set outside the wrappers
    init = '    dObj->detXferAccepted       = false;' + nl
    assert sd.count(init) == 1, 'mutant anchor: init'
    out.append(('accepted flag also set at init', 'D9',
                sd.replace(init, '    dObj->detXferAccepted       = true;' + nl), spi))
    # frame-start clears moved below the early exits (after the write-in-doubt branch)
    clears = ('            /* #1657: a new attempt at this command; see drv_sdspi_local.h. */' + nl +
              '            dObj->cmdNoReply = false;' + nl +
              '            dObj->cmdR1Read = false;' + nl +
              '            dObj->cmdResyncFail = false;' + nl + nl)
    assert sd.count(clears) == 1, 'mutant anchor: clears'
    moved = sd.replace(clears, '')
    anchor = nl + '            dObj->cmdRespTmrFlag = false;' + nl
    assert moved.count(anchor) == 1
    out.append(('flags cleared after the early exits', 'D7',
                moved.replace(anchor, nl + clears + anchor[1:]), spi))
    # each CID-path call (three 'C' sites); dropping any one must fail
    c_call = "lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');"
    start = sd.find(SPAN_START)
    end = sd.find(SPAN_END, start)
    idx = [mm.start() for mm in re.finditer(re.escape(c_call), sd) if start < mm.start() < end]
    assert len(idx) == 3, 'mutant anchor: CID calls %d' % len(idx)
    for k, pos in enumerate(idx):
        out.append(('CID failure %d not counted' % (k + 1), 'D1',
                    sd[:pos] + sd[pos + len(c_call):], spi))
    return out


def main():
    sd = SD.read_text(encoding='utf-8') + '\n' + IFACE.read_text(encoding='utf-8')
    spi = SPI.read_text(encoding='utf-8')
    if '--self-test' in sys.argv:
        base = problems(sd, spi)
        if base:
            print('CONTROL FAILED (unmutated source):')
            for p in base:
                print('  ' + p)
            return 1
        bad = 0
        ms = mutants(sd, spi)
        for name, want, msd, mspi in ms:
            if msd == sd and mspi == spi:
                print('MUTANT INERT (no change): ' + name)
                bad += 1
                continue
            got = problems(msd, mspi)
            if not got:
                print('MUTANT SURVIVED: ' + name)
                bad += 1
            elif not any(g.startswith(want + ':') for g in got):
                print('MUTANT MISSED ITS PIN %s (killed only by %s): %s'
                      % (want, sorted({g.split(':')[0] for g in got}), name))
                bad += 1
        print('self-test: control passes, %d/%d mutants killed' % (len(ms) - bad, len(ms)))
        return 1 if bad else 0
    out = problems(sd, spi)
    for p in out:
        print('FAIL ' + p)
    if not out:
        print('check_1657_detect_wiring: D1-D11 OK (with D1k)')
    return 1 if out else 0


if __name__ == '__main__':
    sys.exit(main())
