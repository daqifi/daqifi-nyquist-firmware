#!/usr/bin/env python3
"""The UDP 30303 discovery socket always gets back to receiving.

The WINC delivers one datagram per recvfrom() request, and only the handler of
that datagram makes the next request. A request the WINC refuses (it has no
buffer free) or completes without data therefore left the socket open with
nothing outstanding: the board stayed on the network and answered no discovery
query until the link went down or the radio restarted.

This check runs the REAL code: socket.c is included whole, and the BIND and
RECVFROM arms of SocketEventCallback, the open and close helpers, and the
health block at the end of wifi_manager_ProcessStateImpl are taken out of
wifi_manager.c, with every static helper and variable they use. Only hif_send /
hif_receive are faked: a chip that remembers the one receive it was asked for
and can refuse requests. Time passes in 5 ms passes of the health block.

  A  normal case: bound, one receive outstanding, a query is answered and the
     next receive is requested; the health block leaves the socket alone.
  B  the re-arm after an answer is refused once.
  C  the first arm after the bind is refused once.
  D  the receive completes with status 0, or with an error status.
  E  the recovery's own bind request, or its first receive, is refused too.
     For B-E: within 5 s a receive is outstanding again and a query is answered.
  F  the WINC refuses every receive for 10 s: the recovery keeps trying, at
     most twice a second, and works when the WINC does.
  G  a closed socket (the link went down) is not opened by the recovery.

What this does NOT prove: how often a real WINC refuses a request, and that it
accepts a new bind on the port right after the close. Both need a board.

Usage: check_udp_discovery_rearm.py [--self-test]
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import (strip_comments,   # noqa: E402
                                          function_span)
from check_1474_mount_failure_reported import (   # noqa: E402
    Refused, read, enclosing_block)

SRC = os.path.normpath(os.path.join(HERE, "..", "..", "firmware", "src"))
WM = os.path.join(SRC, "services", "wifi_services", "wifi_manager.c")
WINC = os.path.join(SRC, "config", "default", "driver", "winc")

SCAFFOLD = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "socket.c"

WDRV_WINC_DEBUG_PRINT_CALLBACK pfWINCDebugPrintCb = NULL;
unsigned gTest881LogE;
#undef LOG_E
#define LOG_E(...) ((void)0)
#define LOG_I(...) ((void)0)
#define LOG_D(...) ((void)0)
#define LOG_E_ONCE(...) ((void)0)
#define LOG_I_ONCE(...) ((void)0)

typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))     /* 1 kHz tick */
static TickType_t gTick;
static TickType_t xTaskGetTickCount(void) { return gTick; }
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)

#define WIFI_MANAGER_UDP_LISTEN_PORT ((uint16_t)30303)
enum { WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN = 1 };
enum { WIFI_MANAGER_EVENT_UDP_SOCKET_CONNECTED, WIFI_MANAGER_EVENT_LINK_ERROR,
       WIFI_MANAGER_EVENT_ERROR };
typedef struct { SOCKET serverSocket; uint32_t socketOpenFails; } wifi_tcp_server_context_t;
typedef struct {
    uint16_t eventFlags;
    SOCKET udpServerSocket;
    wifi_tcp_server_context_t *pTcpServerContext;
    void *pWifiSettings;
} stateMachineInst_t;
static stateMachineInst_t gStateMachineContext;
static bool GetEventFlagStatus(uint16_t f, uint16_t b) { return (f & b) != 0; }
static void SendEvent(int e) { (void)e; }
static void ApplyPowerSavePolicy(stateMachineInst_t *p) { (void)p; }
static void wifi_manager_ServiceConsoleIdleTimeout(void) {}
static void mdns_responder_ServiceHealth(void) {}
static bool wifi_manager_FormUdpAnnouncePacketCB(const void *s, uint8_t *b, uint16_t *n) {
    (void)s; memset(b, 0x5A, 8); *n = 8; return true;
}
const char *inet_ntop(int af, const void *src, char *dst, size_t size) {
    (void)af; (void)src; if (size) dst[0] = '\0'; return dst;
}

/* The chip. */
static int gRefuse[128];                 /* requests of this opcode to refuse */
static int gOpens, gSends;
static SOCKET gBindSock, gRecvSock;      /* -1: nothing outstanding */
static uint16_t gBindSession, gRecvSession;
static uint8_t gReply[128];
int8_t hif_register_cb(uint8_t g, tpfHifCallBack fn) { (void)g; (void)fn; return M2M_SUCCESS; }
int8_t hif_receive(uint32_t addr, uint8_t *buf, uint16_t n, uint8_t done) {
    (void)done;
    if (buf == NULL || addr + n > sizeof gReply) return M2M_ERR_FAIL;
    memcpy(buf, gReply + addr, n);
    return M2M_SUCCESS;
}
int8_t hif_send(uint8_t gid, uint8_t opcode, uint8_t *ctrl, uint16_t ctrlLen,
                uint8_t *data, uint16_t dataLen, uint16_t dataOff) {
    (void)gid; (void)ctrlLen; (void)data; (void)dataLen; (void)dataOff;
    const uint8_t op = opcode & 0x7f;
    if (op == SOCKET_CMD_BIND) gOpens++;
    if (gRefuse[op] > 0) { gRefuse[op]--; return M2M_ERR_MEM_ALLOC; }
    if (op == SOCKET_CMD_BIND) {
        gBindSock = ((tstrBindCmd *)ctrl)->sock;
        gBindSession = ((tstrBindCmd *)ctrl)->u16SessionID;
    } else if (op == SOCKET_CMD_RECVFROM) {
        gRecvSock = ((tstrRecvCmd *)ctrl)->sock;
        gRecvSession = ((tstrRecvCmd *)ctrl)->u16SessionID;
    } else if (op == SOCKET_CMD_CLOSE) {
        if (((tstrCloseCmd *)ctrl)->sock == gRecvSock) gRecvSock = -1;
    } else if (op == SOCKET_CMD_SENDTO) {
        gSends++;
    }
    return M2M_SUCCESS;
}

%(defines)s
%(statics)s
%(protos)s
%(funcs)s

static void SocketEventCallback(SOCKET socket, uint8_t messageType, void *pMessage) {
    static uint8_t udpBuffer[UDP_BUFFER_SIZE];
    switch (messageType) {
%(cases)s
        default: break;
    }
}
static void health(void) { const bool drainTcpRx = true; if (drainTcpRx) %(health)s }

/* The WINC task: deliver a bind completion that is due. */
static void winc(void) {
    if (gBindSock < 0) return;
    tstrBindReply r;
    memset(&r, 0, sizeof r);
    r.sock = gBindSock; r.u16SessionID = gBindSession;
    gBindSock = -1;
    memcpy(gReply, &r, sizeof r);
    m2m_ip_cb(SOCKET_CMD_BIND, sizeof r, 0);
}
/* The outstanding receive completes: n > 0 bytes, or a status <= 0. */
static bool receive_completes(int16_t status) {
    if (gRecvSock < 0) return false;
    tstrRecvReply r;
    memset(&r, 0, sizeof r);
    r.sock = gRecvSock; r.u16SessionID = gRecvSession;
    r.s16RecvStatus = status; r.u16DataOffset = sizeof r;
    gRecvSock = -1;
    memset(gReply, 'q', sizeof gReply);
    memcpy(gReply, &r, sizeof r);
    m2m_ip_cb(SOCKET_CMD_RECVFROM, sizeof r + 32, 0);
    return true;
}
static void pass_ms(int ms) {
    for (int t = 0; t < ms; t += 5) { gTick += 5u; winc(); health(); }
}
static bool answers(void) {
    const int before = gSends;
    return receive_completes(7) && gSends == before + 1;
}

static int fails;
static void expect(const char *what, bool ok) {
    printf("%%s %%s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}
/* The state machine opens the socket; the bind completes on the next pass. */
static void open_socket(void) {
    memset((void *)gastrSockets, 0, sizeof gastrSockets);
    memset(gRefuse, 0, sizeof gRefuse);
    memset(&gStateMachineContext, 0, sizeof gStateMachineContext);
    gpfAppSocketCb = SocketEventCallback;
    gBindSock = gRecvSock = -1;
    gOpens = gSends = 0;
    gTick += 60000u;
    if (OpenUdpSocket(&gStateMachineContext.udpServerSocket))
        gStateMachineContext.eventFlags |= WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN;
}
static void recovers(const char *what) {
    char b[160];
    pass_ms(5000);
    snprintf(b, sizeof b, "%%s: a receive is outstanding again", what);
    expect(b, gRecvSock >= 0 && gRecvSock == gStateMachineContext.udpServerSocket);
    snprintf(b, sizeof b, "%%s: the next two queries are answered", what);
    expect(b, answers() && answers());
}

int main(void) {
    open_socket(); pass_ms(10);
    expect("A bound: a receive is outstanding", gRecvSock >= 0);
    expect("A two queries are answered", answers() && answers());
    pass_ms(10000);
    expect("A the health block leaves a working socket alone", gOpens == 1);

    open_socket(); pass_ms(10);
    gRefuse[SOCKET_CMD_RECVFROM] = 1;
    expect("B the query is answered", answers());
    recovers("B its re-arm was refused");

    open_socket();
    gRefuse[SOCKET_CMD_RECVFROM] = 1;
    recovers("C the first arm was refused");

    open_socket(); pass_ms(10);
    (void)receive_completes(0);
    recovers("D a receive ended with status 0");
    open_socket(); pass_ms(10);
    (void)receive_completes(SOCK_ERR_CONN_ABORTED);
    recovers("D a receive ended with an error");

    open_socket(); pass_ms(10);
    gRefuse[SOCKET_CMD_RECVFROM] = 1;
    (void)answers();
    gRefuse[SOCKET_CMD_BIND] = 1;
    recovers("E the recovery's bind was refused");
    open_socket(); pass_ms(10);
    gRefuse[SOCKET_CMD_RECVFROM] = 2;
    (void)answers();
    recovers("E the recovery's receive was refused");

    open_socket(); pass_ms(10);
    gRefuse[SOCKET_CMD_RECVFROM] = 1000000;
    (void)answers();
    gOpens = 0;
    pass_ms(10000);
    expect("F the recovery keeps trying, at most twice a second",
           gOpens >= 2 && gOpens <= 20);
    gRefuse[SOCKET_CMD_RECVFROM] = 0;
    recovers("F the WINC accepts requests again");

    open_socket(); pass_ms(10);
    gRefuse[SOCKET_CMD_RECVFROM] = 1;
    (void)answers();
    (void)CloseUdpSocket(&gStateMachineContext.udpServerSocket);
    gStateMachineContext.eventFlags = 0;
    gOpens = 0;
    pass_ms(10000);
    expect("G a socket closed with the link stays closed",
           gOpens == 0 && gStateMachineContext.udpServerSocket == -1);

    printf("%%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""


def case_text(body, name):
    """`case NAME:` with its text, up to the next SOCKET_MSG_ case."""
    m = re.search(r"case\s+%s\s*:" % name, body)
    nxt = m and re.search(r"case\s+SOCKET_MSG_\w+\s*:", body[m.end():])
    if not nxt:
        raise Refused("SocketEventCallback has no %s arm" % name)
    return body[m.start():m.end() + nxt.start()]


def closure(code, text):
    """The static functions, static variables and object-like macros of
    wifi_manager.c that `text` uses and the scaffold does not provide."""
    have = set(re.findall(r"\w+", SCAFFOLD)) - {"UDP_BUFFER_SIZE", "OpenUdpSocket",
                                               "CloseUdpSocket"}
    funcs, statics, defines, todo = [], [], [], [text]
    while todo:
        for name in sorted(set(re.findall(r"[A-Za-z_]\w+", todo.pop()))):
            if name in have:
                continue
            m = re.search(r"^[ \t]*#[ \t]*define[ \t]+%s[ \t]+[^\n]*[^\n\\]$" % name,
                          code, re.M)
            d = re.search(r"^static\b[^;(){}=\n]*\b%s\s*[=;\[][^{}\n]*" % name, code, re.M)
            f = re.search(r"^static\b[^;{}=]*\b%s\s*\([^;{]*\)\s*\{" % name, code, re.M)
            if m:
                defines.append(m.group(0))
                todo.append(m.group(0))
            elif d:
                statics.append(d.group(0))
                todo.append(d.group(0))
            elif f:
                funcs.append(code[f.start():function_span(code, name)[1] + 1])
                todo.append(funcs[-1])
            else:
                continue
            have.add(name)
    protos = [re.match(r"[^{]*", f).group(0).rstrip() + ";" for f in funcs]
    return dict(funcs="\n".join(funcs), statics="\n".join(statics),
                defines="\n".join(defines), protos="\n".join(protos))


def build(text):
    code = strip_comments(text)
    span = function_span(code, "SocketEventCallback")
    pump = function_span(code, "wifi_manager_ProcessStateImpl")
    if span is None or pump is None:
        raise Refused("SocketEventCallback or wifi_manager_ProcessStateImpl is gone")
    body = code[span[0]:span[1]]
    cases = case_text(body, "SOCKET_MSG_BIND") + case_text(body, "SOCKET_MSG_RECVFROM")
    health = enclosing_block(code[pump[0]:pump[1] + 1],
                             "mdns_responder_ServiceHealth()", "health block")
    parts = closure(code, cases + health + " OpenUdpSocket CloseUdpSocket")
    return SCAFFOLD % dict(parts, cases=cases, health=health)


def check(text, workdir):
    """-> (ok, output). Refused propagates."""
    src, exe = (os.path.join(workdir, "udp" + x) for x in (".c", ""))
    with open(src, "w") as fh:
        fh.write(build(text))
    inc = [os.path.join(HERE, "stubs", "hif_881"), os.path.join(HERE, "stubs", "sdspi_1217"),
           os.path.join(WINC, "drv", "driver"), os.path.join(WINC, "drv", "socket")]
    inc += sorted(d for d in glob.glob(os.path.join(WINC, "include", "**"), recursive=True)
                  if os.path.isdir(d))
    cmd = [os.environ.get("CC", "gcc"), "-std=gnu11", "-O0", "-Wall",
           "-Werror=implicit-function-declaration", "-Wno-unused-function",
           "-Wno-unused-variable"] + ["-I" + d for d in inc] + ["-o", exe, src]
    cp = subprocess.run(cmd, capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused("compile failed:\n%s" % cp.stderr[-4000:])
    rp = subprocess.run([exe], capture_output=True, text=True, timeout=60)
    return rp.returncode == 0, rp.stdout


REARM = ("                if (recvfrom(socket, udpBuffer, UDP_BUFFER_SIZE, 0) != SOCK_ERR_NO_ERROR) {\n"
         "                    gUdpDiscoveryDeaf = true;\n                }\n            } else if")

# (label, old, new): each breaks ONE guarded property.
MUTANTS = (
    ("the refused re-arm after an answer is not noticed", REARM, "                (void)recvfrom("
     "socket, udpBuffer, UDP_BUFFER_SIZE, 0);\n            } else if"),
    ("the refused first arm is not noticed",
     "                    if (recvfrom(socket, udpBuffer, UDP_BUFFER_SIZE, 0) != SOCK_ERR_NO_ERROR) {\n"
     "                        gUdpDiscoveryDeaf = true;\n                    }\n"
     "                    SendEvent(",
     "                    (void)recvfrom(socket, udpBuffer, UDP_BUFFER_SIZE, 0);\n"
     "                    SendEvent("),
    ("a receive that ends without data is not noticed",
     "            } else if (socket == gStateMachineContext.udpServerSocket) {\n",
     "            } else if (0) {\n"),
    ("a refused bind is not noticed",
     "        if (bindResult != SOCK_ERR_NO_ERROR) {\n", "        if (0) {\n"),
    ("nothing re-opens the socket",
     "        ServiceUdpDiscoverySocket(&gStateMachineContext);", "        "),
    ("the recovery only asks again (the driver sends nothing)",
     "    CloseUdpSocket(&pInstance->udpServerSocket);\n"
     "    OpenUdpSocket(&pInstance->udpServerSocket);",
     "    { static uint8_t b[8]; gUdpDiscoveryDeaf =\n"
     "        recvfrom(pInstance->udpServerSocket, b, sizeof b, 0) != SOCK_ERR_NO_ERROR; }"),
    ("the attempts are not spaced",
     "    if ((TickType_t)(now - lastAttemptTick) < pdMS_TO_TICKS(UDP_DISCOVERY_REOPEN_MS)) {",
     "    if (0) {"),
    ("a socket closed with the link is opened",
     "    if (!gUdpDiscoveryDeaf ||\n        !GetEventFlagStatus(pInstance->eventFlags, "
     "WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN)) {",
     "    if (!gUdpDiscoveryDeaf) {"),
)


def self_test():
    base = read(WM)
    work = tempfile.mkdtemp(prefix="check_udp_")
    fails = 0
    try:
        ok, out = check(base, work)
        print("baseline (the real source): %s" % ("ok" if ok else "FAIL"))
        if not ok:
            print(out)
            fails += 1
        for label, old, new in MUTANTS:
            if base.count(old) != 1:
                print("FAIL mutant %r: anchor not unique or absent (%d)"
                      % (label, base.count(old)))
                fails += 1
                continue
            mok, mout = check(base.replace(old, new), work)
            why = next((ln for ln in mout.splitlines()
                        if ln.startswith("FAIL")), "")
            print("%s mutant reported: %s  [%s]" % (
                "ok  " if not mok else "FAIL", label, why.strip()))
            fails += 1 if mok else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("self-test: %d failure(s)" % fails)
    return 1 if fails else 0


def main(argv):
    if "--self-test" in argv[1:]:
        return self_test()
    work = tempfile.mkdtemp(prefix="check_udp_")
    try:
        ok, out = check(read(WM), work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    sys.stdout.write(out)
    print("check_udp_discovery_rearm: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
