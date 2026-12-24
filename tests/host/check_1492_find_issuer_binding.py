#!/usr/bin/env python3
"""#1492 wiring pins: a FINd? sweep issued over TCP stays its issuer's.

The sweep (SCPIInterface.c) does not build on the host, so this reads the real
source, comments stripped, and pins the wiring the fix depends on:

  W1  the WiFi stream writer (wifi_manager_WriteToBuffer) goes through
      wifi_tcp_server_WriteStream, which uses wifi_tcp_server_WriteBufferFor
      the bound generation when bound -- so a bound stream never reaches a
      later client;
  W2  the sweep binds the stream to its issuer only when the issuer is TCP,
      and unbinds it, the same way, exactly once each;
  W3  FindMeasureStep's arm refuses when the issuer is gone: FindIssuerGone is
      read inside the arm's critical section, blocks the IsEnabled publish and
      counts as an arm refusal;
  W4  an issuer that left queues no SCPI error: the arm's *outStopRequested
      excludes it, and the observation path that discards on it sets
      *outStopRequested false -- the TCP error queue now serves the NEXT
      client, which must not read this sweep's -200;
  W5  the settle and the dwell wait through FindWaitWhileIssuerPresent, not a
      bare vTaskDelay, and the discard on an issuer that left comes BEFORE the
      stop discard (so its no-error rule wins when both hold);
  W6  the stall clock is fed and obeyed: hand-offs are counted only where a
      send was accepted, confirmations only for a completion above 0 bytes,
      STATS:CLEar touches neither count, the wait loop asks FindLinkStalled
      (TCP issuers only, with the FIND_LINK_STALL_MS limit), one clock serves
      the whole sweep, and a trip answers LINK_STALLED ahead of the arm
      tokens. The clock's own logic is test_1492_stall_clock.c.;
  W7  a send goes only to the connection its bytes were queued for: the
      session is published before the generation and the socket, and the one
      send copies it, THEN refuses a pending buffer reset, then passes that
      copy on. test_1492_session_send.c runs the interleavings; socket.c's
      half is in test_1410_accept_recv_pending.c.

    python3 check_1492_find_issuer_binding.py [--self-test]
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2] / 'firmware' / 'src' / 'services'
SCPI = ROOT / 'SCPI' / 'SCPIInterface.c'
TCP = ROOT / 'wifi_services' / 'wifi_tcp_server.c'
MGR = ROOT / 'wifi_services' / 'wifi_manager.c'


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)),
                  text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def body(text, signature):
    i = text.find(signature)
    if i < 0:
        return None
    j = text.index('{', i)
    depth = 0
    for k in range(j, len(text)):
        if text[k] == '{':
            depth += 1
        elif text[k] == '}':
            depth -= 1
            if depth == 0:
                return text[j:k + 1]
    return None


def squash(s):
    return re.sub(r'\s+', ' ', s)


def problems(scpi_raw, tcp_raw, mgr_raw):
    scpi = strip_comments(scpi_raw)
    tcp = strip_comments(tcp_raw)
    mgr = strip_comments(mgr_raw)
    out = []

    # W1
    w2b = body(mgr, 'size_t wifi_manager_WriteToBuffer(')
    if w2b is None or 'wifi_tcp_server_WriteStream(' not in w2b:
        out.append('W1: wifi_manager_WriteToBuffer does not go through '
                   'wifi_tcp_server_WriteStream')
    ws = body(tcp, 'size_t wifi_tcp_server_WriteStream(')
    if ws is None:
        out.append('W1: wifi_tcp_server_WriteStream not found')
    else:
        m = re.search(r'if\s*\(\s*gStreamBound\s*\)\s*\{\s*return\s+'
                      r'wifi_tcp_server_WriteBufferFor\s*\(\s*'
                      r'gStreamBoundGeneration\s*,', ws)
        if not m:
            out.append('W1: WriteStream does not route a bound stream through '
                       'WriteBufferFor(gStreamBoundGeneration, ...)')

    # W2
    claimed = body(scpi, 'static scpi_result_t SCPI_WifiFindRateClaimed(')
    if claimed is None:
        return out + ['SCPI_WifiFindRateClaimed not found']
    c = squash(claimed)
    binds = re.findall(r'if \( ?basis\.issuerTcp ?\) \{ '
                       r'wifi_tcp_server_BindStream\( ?basis\.issuerGeneration ?\); \}', c)
    unbinds = re.findall(r'if \( ?basis\.issuerTcp ?\) \{ const TickType_t qStart'
                         r'.*?wifi_tcp_server_UnbindStream\( ?\); \}', c)
    if len(binds) != 1 or c.count('wifi_tcp_server_BindStream(') != 1:
        out.append('W2: the sweep must bind exactly once, guarded by issuerTcp')
    if c.count('wifi_tcp_server_UnbindStream(') != 1:
        out.append('W2: the sweep must unbind exactly once')
    if not re.search(r'if \( ?basis\.issuerTcp ?\) \{ const TickType_t qStart = '
                     r'xTaskGetTickCount\(\); while \(!Streaming_TasksAreQuiescent\(\)\) '
                     r'\{.*?\} wifi_tcp_server_UnbindStream\( ?\); \}', c):
        out.append('W2: the unbind must wait for the encoder to be quiescent '
                   '(an in-flight packet would reach the next client)')
    if binds and unbinds and c.find(binds[0]) > c.find(unbinds[0]):
        out.append('W2: the unbind comes before the bind')
    if binds and c.find(binds[0]) < c.find('PrepareStreamingBuffers('):
        out.append('W2: the bind must follow the buffer prepare (its early '
                   'return would leak the binding)')
    if not re.search(r'\.issuerTcp\s*=\s*wifi_tcp_server_ContextIsTcp\(\s*context\s*\)',
                     claimed):
        out.append('W2: basis.issuerTcp is not taken from the context')
    if not re.search(r'\.issuerGeneration\s*=\s*wifi_tcp_server_ContextIsTcp\(\s*'
                     r'context\s*\)\s*\?\s*wifi_tcp_server_GetIssuerGeneration\(\s*\)',
                     claimed):
        out.append('W2: basis.issuerGeneration is not the ISSUER generation')

    step = body(scpi, 'static bool FindMeasureStep(')
    if step is None:
        return out + ['FindMeasureStep not found']
    s = squash(step)

    # W3
    crit = re.search(r'taskENTER_CRITICAL\(\); issuerLeft = FindIssuerGone\(basis\);'
                     r'(.*?)taskEXIT_CRITICAL\(\);', s)
    if not crit:
        out.append('W3: FindIssuerGone is not read first inside the arm\'s '
                   'critical section')
    elif not re.search(r'if \(!cfgBusy && !mappingMoved && !inputsGone && '
                       r'!stopRequested && !issuerLeft(?: && ![A-Za-z]+)*\) '
                       r'\{ cfg->ClockPeriod',
                       crit.group(1)):   # #1712 appends !sdBenchBusy
        out.append('W3: issuerLeft does not block the IsEnabled publish')
    if not re.search(r'const bool armRefused = cfgBusy \|\| mappingMoved \|\| '
                     r'inputsGone \|\| stopRequested \|\| issuerLeft'
                     r'(?: \|\| [A-Za-z]+)*;', s):   # #1712 appends sdBenchBusy
        out.append('W3: issuerLeft is not an arm refusal')

    # W4
    if not re.search(r'\*outStopRequested = stopRequested && !issuerLeft;', s):
        out.append('W4: the arm\'s *outStopRequested does not exclude issuerLeft')
    disc = re.search(r'if \(issuerLeftInDwell \|\| FindIssuerGone\(basis\)\) \{'
                     r'(.*?)\}', s)
    if not disc:
        out.append('W4: no observation discard on an issuer that left')
    else:
        d = disc.group(1)
        if '*outStopRequested = false;' not in d or '*outStartFailed = true;' not in d \
                or 'return false;' not in d:
            out.append('W4: the issuer discard must set *outStopRequested '
                       'false, *outStartFailed true, and return')

    # W5
    if not re.search(r'bool issuerLeftInDwell = FindWaitWhileIssuerPresent\(basis, '
                     r'pdMS_TO_TICKS\(FIND_SETTLE_MS\)\);', s):
        out.append('W5: the settle does not wait through FindWaitWhileIssuerPresent')
    if 'vTaskDelay(pdMS_TO_TICKS(FIND_SETTLE_MS))' in s:
        out.append('W5: a bare settle vTaskDelay is back')
    if not re.search(r'issuerLeftInDwell = FindWaitWhileIssuerPresent\(basis, stepTicks\);', s):
        out.append('W5: the dwell does not wait through FindWaitWhileIssuerPresent')
    if 'vTaskDelay(stepTicks)' in s:
        out.append('W5: a bare dwell vTaskDelay is back')
    if disc:
        stop = s.find('if (stopAfterObs) {')
        if stop < 0 or s.find(disc.group(0)) > stop:
            out.append('W5: the issuer discard must come before the stop discard')

    # W6
    t = squash(tcp)
    flush = body(tcp, 'static bool TcpServerFlush(')
    f = squash(flush) if flush else ''
    if t.count('client.sendsHanded++;') != 1 or not re.search(
            r'else if \(sockRet == SOCK_ERR_NO_ERROR\) \{ taskENTER_CRITICAL\(\);'
            r'[^}]*client\.sendsHanded\+\+; taskEXIT_CRITICAL\(\);', f):
        out.append('W6: sendsHanded must be counted once, where send() accepted')
    comp = body(tcp, 'void wifi_tcp_server_SendCompleted(')
    k = squash(comp) if comp else ''
    if t.count('client->sendsConfirmed++;') != 1 or not re.search(
            r'taskENTER_CRITICAL\(\);.*?if \(sentBytes > 0\) \{ '
            r'client->sendsConfirmed\+\+; \}.*?taskEXIT_CRITICAL\(\);', k):
        out.append('W6: sendsConfirmed must be counted only for a completion '
                   'that confirmed at least one byte')
    if re.search(r'sends(Handed|Confirmed)', scpi):
        out.append('W6: SCPIInterface.c must not touch the raw counts '
                   '(a STATS:CLEar that did would move the clock)')
    if not re.search(r'^#define FIND_LINK_STALL_MS\s+10000u\s*$', scpi, re.M):
        out.append('W6: FIND_LINK_STALL_MS is not 10000u')
    stalled = body(scpi, 'static bool FindLinkStalled(')
    q = squash(stalled) if stalled else ''
    if not re.search(r'^\{ if \(!basis->issuerTcp\) \{ return false; \}', q) \
            or not re.search(r'return FindStallClockUpdate\(basis->stall, '
                             r'\(uint32_t\)xTaskGetTickCount\(\), p\.handed, '
                             r'p\.confirmed, p\.inFlight, '
                             r'\(uint32_t\)pdMS_TO_TICKS\(FIND_LINK_STALL_MS\)\);', q):
        out.append('W6: FindLinkStalled must skip USB sweeps and feed the '
                   'clock handed, confirmed, inFlight and the limit')
    wait = body(scpi, 'static bool FindWaitWhileIssuerPresent(')
    if not re.search(r'if \(FindIssuerGone\(basis\) \|\| FindLinkStalled\(basis\)\) '
                     r'\{ return true; \}', squash(wait) if wait else ''):
        out.append('W6: the wait loop does not end on a stalled link')
    if c.count('FindStallClockInit(') != 1 or '.stall = &stallClock' not in c \
            or c.find('FindStallClockInit(') > c.find('FindMeasureStep('):
        out.append('W6: one stall clock must be started once, before the steps')
    if not re.search(r'if \(stallClock\.tripped\) reason = "LINK_STALLED"; '
                     r'else if \(startFailed && !anyStepMeasured\) '
                     r'reason = "START_REFUSED";', c):
        out.append('W6: a tripped clock must answer LINK_STALLED, ahead of the '
                   'arm tokens')

    # W7
    fl = squash(flush) if flush else ''
    if re.search(r'(?<!\w)send\((?!\))', tcp) \
            or tcp.count('socketDaqifiSendOnSession(') != 2 \
            or not re.search(r'const uint16_t session = gpServerData->client\.'
                             r'sessionId; if \(gpServerData->client\.'
                             r'pendingBufferReset\) \{ return false; \} '
                             r'sockRet = socketDaqifiSendOnSession\(gpServerData'
                             r'->client\.clientSocket,[^;]*?, 0, session\);', fl):
        out.append('W7: the one send must copy the session, THEN refuse a '
                   'pending reset, then send on that copy')
    pub = squash(body(tcp, 'void wifi_tcp_server_PublishAccepted(') or '')
    at = [pub.find(x) for x in ('client.sessionId = socketDaqifiSessionId(sock);',
                                'client.connGeneration++;',
                                'client.clientSocket = sock;')]
    if -1 in at or at != sorted(at):
        out.append('W7: PublishAccepted must store the session, then the '
                   'generation, then the socket')
    return out


def _real():
    return (SCPI.read_text(encoding='utf-8', errors='replace'),
            TCP.read_text(encoding='utf-8', errors='replace'),
            MGR.read_text(encoding='utf-8', errors='replace'))


def self_test():
    scpi, tcp, mgr = _real()
    base = problems(scpi, tcp, mgr)
    rows = [('the real source passes', base == [], base)]
    muts = [
        ('W1 writer bypasses WriteStream', 'mgr',
         'return wifi_tcp_server_WriteStream(pData, len);',
         'return wifi_tcp_server_WriteBuffer(pData, len);'),
        ('W1 bound stream not generation-gated', 'tcp',
         'return wifi_tcp_server_WriteBufferFor(gStreamBoundGeneration, data, len);',
         'return wifi_tcp_server_WriteBuffer(data, len);'),
        ('W2 unbind removed', 'scpi',
         'wifi_tcp_server_UnbindStream();', ';'),
        ('W2 unbind no longer waits for the encoder', 'scpi',
         'while (!Streaming_TasksAreQuiescent()) {\n            if ((xTaskGetTickCount() - qStart) > pdMS_TO_TICKS(200)) {\n                LOG_E("WIFI:FIND',
         'while (0) {\n            if ((xTaskGetTickCount() - qStart) > pdMS_TO_TICKS(200)) {\n                LOG_E("WIFI:FIND'),
        ('W2 generation = current, not issuer', 'scpi',
         '? wifi_tcp_server_GetIssuerGeneration() : 0u,',
         '? 0u : 0u,'),
        ('W3 publish ignores issuerLeft', 'scpi',
         '!stopRequested &&\n        !issuerLeft && !sdBenchBusy) {',
         '!stopRequested && !sdBenchBusy) {'),
        ('W4 issuer queues the stop error', 'scpi',
         '*outStopRequested = stopRequested && !issuerLeft;',
         '*outStopRequested = stopRequested;'),
        ('W5 dwell back to a bare delay', 'scpi',
         'issuerLeftInDwell = FindWaitWhileIssuerPresent(basis, stepTicks);',
         'vTaskDelay(stepTicks);'),
        ('W6 zero-byte completion counts as confirmed', 'tcp',
         'if (sentBytes > 0) {', 'if (sentBytes >= -99) {'),
        ('W6 hand-offs not counted', 'tcp',
         'gpServerData->client.sendsHanded++;   // #1492\n', '\n'),
        ('W6 wait loop ignores the stall', 'scpi',
         'if (FindIssuerGone(basis) || FindLinkStalled(basis)) {',
         'if (FindIssuerGone(basis)) {'),
        ('W6 clock applied to USB sweeps', 'scpi',
         'if (!basis->issuerTcp) {\n        return false;\n    }\n', ''),
        ('W6 in-flight sends not fed to the clock', 'scpi',
         'p.handed, p.confirmed, p.inFlight,', 'p.handed, p.confirmed, 0u,'),
        ('W6 limit changed', 'scpi',
         '#define FIND_LINK_STALL_MS      10000u',
         '#define FIND_LINK_STALL_MS      100000u'),
        ('W6 a stall answers an arm token', 'scpi',
         'if (stallClock.tripped)     reason = "LINK_STALLED";',
         'if (false)                  reason = "LINK_STALLED";'),
        ('W6 STATS:CLEar resets the counts', 'scpi',
         'SCPI_ClearStreamStats(scpi_t * context) {\n    Streaming_ClearStats();',
         'SCPI_ClearStreamStats(scpi_t * context) {\n    Streaming_ClearStats();\n'
         '    wifi_manager_GetTcpServerContext()->client.sendsConfirmed = 0;'),
        ('W7 the flush sends with no expected session', 'tcp',
         'writeBufferLength, 0, session);', 'writeBufferLength, 0, 0);'),
        ('W7 the pending reset not checked', 'tcp',
         'if (gpServerData->client.pendingBufferReset) {\n        return false;',
         'if (false) {\n        return false;'),
        ('W7 the session copied after the pending check', 'tcp',
         'const uint16_t session = gpServerData->client.sessionId;\n'
         '    if (gpServerData->client.pendingBufferReset) {\n'
         '        return false;   // the next wMutex holder discards the old client\'s bytes\n'
         '    }\n',
         'if (gpServerData->client.pendingBufferReset) {\n        return false;\n    }\n'
         '    const uint16_t session = gpServerData->client.sessionId;\n'),
        ('W7 the session not published', 'tcp',
         'gpServerData->client.sessionId = socketDaqifiSessionId(sock);', ';'),
    ]
    for label, which, a, b in muts:
        src = {'scpi': scpi, 'tcp': tcp, 'mgr': mgr}
        if src[which].count(a) != 1:
            rows.append(('mutant anchor present: ' + label, False,
                         src[which].count(a)))
            continue
        src[which] = src[which].replace(a, b)
        got = problems(src['scpi'], src['tcp'], src['mgr'])
        rows.append(('mutant caught: ' + label, bool(got), got[:1]))
    bad = 0
    for label, ok, got in rows:
        bad += not ok
        print('%-4s %-50s -> %r' % ('ok' if ok else 'FAIL', label, got))
    return bad


def main():
    if '--self-test' in sys.argv[1:]:
        sys.exit(1 if self_test() else 0)
    probs = problems(*_real())
    for p in probs:
        print('#1492: ' + p)
    if probs:
        sys.exit(1)
    print('#1492: FINd? issuer binding wired (W1-W7)')


if __name__ == '__main__':
    main()
