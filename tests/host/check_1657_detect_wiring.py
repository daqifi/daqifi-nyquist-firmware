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
  D3  lDRV_SDSPI_DetectPollDone has exactly six callers, all in that span: a
      new caller is a new path that needs its own review.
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
  D7  The kinds rest on three per-command flags. All three are cleared at the
      top of DRV_SDSPI_CMD_FRAME_PACKET, before its early exits (the aborted
      transfer refusal and the write-in-doubt resync), so no exit inherits an
      earlier command's flags; cmdNoReply is set only where ncrTries runs out,
      before the error state; cmdR1Read only where the response arrives
      (right before the response-type switch);
      cmdResyncFail only in lDRV_SDSPI_WriteResyncEnd's failure branch, before
      its error state. Exactly one set of each.

--self-test first checks the UNMUTATED source passes (the control), then runs
every pin against mutated copies, each of which must fail.
"""
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SD = REPO / 'firmware/src/config/default/driver/sdspi/src/drv_sdspi.c'
SPI = REPO / 'firmware/src/config/default/driver/spi/src/drv_spi.c'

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
    if len(calls) != 6 or len(inside) != 6:
        out.append('D3: %d callers of %s (%d in the poll span), want exactly 6, '
                   'all in the span' % (len(calls), DONE.rstrip('('), len(inside)))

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
    h = helper.find('if (clientObj->handoverArm)')
    if h < 0:
        out.append('D6: the helper does not record the handover')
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
    return out


def mutants(sd, spi):
    """(name, sd, spi) -- each must produce at least one problem."""
    def m(name, old, new, which='sd', count=1):
        src = sd if which == 'sd' else spi
        assert src.count(old) >= 1, 'mutant %s: anchor missing' % name
        mut = src.replace(old, new, count)
        return (name, mut if which == 'sd' else sd, mut if which == 'spi' else spi)

    nl = '\n'
    q = "(uint8_t)'"
    out = [
        m('R1 failure not counted',
          "                    lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'R');" + nl, ''),
        m('CMD10 error not counted',
          '                lDRV_SDSPI_DetectPollDone(dObj, lDRV_SDSPI_DetectCmdErrorKind(dObj));' + nl, ''),
        m('good poll not counted',
          '                    lDRV_SDSPI_DetectPollDone(dObj, 0U);' + nl, ''),
        m('good poll counted as a failure',
          '                    lDRV_SDSPI_DetectPollDone(dObj, 0U);',
          "                    lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');"),
        m('R1 site records C', "lDRV_SDSPI_DetectPollDone(dObj, " + q + "R');",
          "lDRV_SDSPI_DetectPollDone(dObj, " + q + "C');"),
        m('CMD10 error recorded as a constant X',
          'lDRV_SDSPI_DetectPollDone(dObj, lDRV_SDSPI_DetectCmdErrorKind(dObj));',
          "lDRV_SDSPI_DetectPollDone(dObj, " + q + "X');"),
        m('arm before the lock is granted',
          '                if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == true)' + nl +
          '                {' + nl +
          "                    /* #1657: record what the poll's first transfer follows. */" + nl +
          '                    DRV_SPI_HandoverArm(dObj->spiDrvHandle);' + nl,
          '                DRV_SPI_HandoverArm(dObj->spiDrvHandle);' + nl +
          '                if (DRV_SDSPI_SPIExclusiveAccess(dObj, true) == true)' + nl +
          '                {' + nl),
        m('arm removed',
          '                    DRV_SPI_HandoverArm(dObj->spiDrvHandle);' + nl, ''),
        m('extra caller outside the span',
          '        case DRV_SDSPI_CMD_DETECT_IDLE_STATE:' + nl,
          '        case DRV_SDSPI_CMD_DETECT_IDLE_STATE:' + nl +
          '            lDRV_SDSPI_DetectPollDone(dObj, 0U);' + nl),
        # drv_spi
        m('note called after lastClientHandle moves on',
          '    lDRV_SPI_HandoverNote(dObj, clientObj, transferObj);' + nl, '', which='spi'),
        m('handover record removed', '    if (clientObj->handoverArm)' + nl,
          '    if (false)' + nl, which='spi'),
        m('valid set before the values',
          '        clientObj->handoverPrevOther = (transferObj->clientHandle != dObj->lastClientHandle);' + nl,
          '        clientObj->handoverValid = true;' + nl +
          '        clientObj->handoverPrevOther = (transferObj->clientHandle != dObj->lastClientHandle);' + nl,
          which='spi'),
        m('arm sets before it clears',
          '    clientObj->handoverValid = false;' + nl +
          '    clientObj->handoverArm = true;' + nl,
          '    clientObj->handoverArm = true;' + nl +
          '    clientObj->handoverValid = false;' + nl, which='spi'),
        m('lastTxByte also written outside the helper',
          '    dObj->lastClientHandle          = DRV_HANDLE_INVALID;' + nl,
          '    dObj->lastClientHandle          = DRV_HANDLE_INVALID;' + nl +
          '    dObj->lastTxByte = 0U;' + nl, which='spi'),
        # flags
        m('no-reply flag not cleared at frame start',
          '            dObj->cmdNoReply = false;' + nl, ''),
        m('R1-read flag not cleared at frame start',
          '            dObj->cmdR1Read = false;' + nl, ''),
        m('resync flag not cleared at frame start',
          '            dObj->cmdResyncFail = false;' + nl, ''),
        m('no-reply flag never set',
          '                        dObj->cmdNoReply = true;    /* #1657 */' + nl, ''),
        m('no-reply flag set on every R1 byte',
          '                    dObj->ncrTries--;' + nl,
          '                    dObj->ncrTries--;' + nl +
          '                    dObj->cmdNoReply = true;' + nl),
        m('R1-read flag never set',
          '                dObj->cmdR1Read = true;     /* #1657 */' + nl, ''),
        m('resync flag never set',
          '        dObj->cmdResyncFail = true;     /* #1657 */' + nl, ''),
    ]
    # clears moved below the early exits (after the write-in-doubt branch)
    clears = ('            /* #1657: a new attempt at this command; see drv_sdspi_local.h. */' + nl +
              '            dObj->cmdNoReply = false;' + nl +
              '            dObj->cmdR1Read = false;' + nl +
              '            dObj->cmdResyncFail = false;' + nl + nl)
    assert sd.count(clears) == 1, 'mutant anchor: clears'
    moved = sd.replace(clears, '')
    anchor = nl + '            dObj->cmdRespTmrFlag = false;' + nl
    assert moved.count(anchor) == 1
    out.append(('flags cleared after the early exits',
                moved.replace(anchor, nl + clears + anchor[1:]), spi))
    # each CID-path call (three 'C' sites); dropping any one must fail
    c_call = "lDRV_SDSPI_DetectPollDone(dObj, (uint8_t)'C');"
    start = sd.find(SPAN_START)
    idx = [mm.start() for mm in re.finditer(re.escape(c_call), sd) if mm.start() > start]
    for k, pos in enumerate(idx):
        out.append(('CID failure %d not counted' % (k + 1),
                    sd[:pos] + sd[pos + len(c_call):], spi))
    return out


def main():
    sd = SD.read_text(encoding='utf-8')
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
        for name, msd, mspi in ms:
            if msd == sd and mspi == spi:
                print('MUTANT INERT (no change): ' + name)
                bad += 1
                continue
            if not problems(msd, mspi):
                print('MUTANT SURVIVED: ' + name)
                bad += 1
        print('self-test: control passes, %d/%d mutants killed' % (len(ms) - bad, len(ms)))
        return 1 if bad else 0
    out = problems(sd, spi)
    for p in out:
        print('FAIL ' + p)
    if not out:
        print('check_1657_detect_wiring: D1-D7 OK (with D1k)')
    return 1 if out else 0


if __name__ == '__main__':
    sys.exit(main())
