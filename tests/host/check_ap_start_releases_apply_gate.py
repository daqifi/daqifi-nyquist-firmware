#!/usr/bin/env python3
"""Every soft AP start ends the APPLY that asked for it.

An APPLY closes a gate (gApplyInProgress) that refuses the next APPLY until
the WiFi state machine reaches a steady state, or for 30 s
(WIFI_APPLY_GATE_TIMEOUT_MS). AP_STARTED is one of the steady states. MainState
starts the soft AP in two places: the INIT case (AP entered from another mode
or after a radio reset) and the REINIT case (AP already running: stop, set up,
start again). Only the first released the gate, so on a board in AP mode a
second APPLY was refused with -200 for 30 s while the AP was up.

wifi_manager.c does not build on the host, so this check takes the block around
each `SetEventFlag(..., AP_STARTED)` out of the real source, compiles it with
stubs for the WINC driver and the sockets, and runs it with the gate closed:

  B1  the start succeeds: AP_STARTED is set and the gate is open, with its
      deadline cleared.
  B2  WDRV_WINC_APStart fails: no AP_STARTED, an ERROR event, and the gate stays
      closed -- the retry that follows is still the same APPLY.
  P   there are two such blocks, and each clears the deadline before the flag
      (the order the INIT site's comment explains).

Usage: check_ap_start_releases_apply_gate.py [--self-test]
"""
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from check_1427_mask_width_wiring import strip_comments   # noqa: E402
from check_1474_mount_failure_reported import (   # noqa: E402
    Refused, read, enclosing_block, compile_run)

WM = os.path.normpath(os.path.join(
    HERE, "..", "..", "firmware", "src", "services", "wifi_services",
    "wifi_manager.c"))

STARTED = re.compile(r"SetEventFlag\s*\(\s*&pInstance->eventFlags\s*,\s*"
                     r"WIFI_MANAGER_STATE_FLAG_AP_STARTED\s*\)\s*;")
RELEASE = re.compile(r"gApplyInProgressDeadlineTick\s*=\s*0\s*;\s*"
                     r"gApplyInProgress\s*=\s*false\s*;")

SCAFFOLD = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(TickType_t t) { (void)t; }
#define LOG_E(...) ((void)0)
#define LOG_D(...) ((void)0)

enum { WIFI_MANAGER_STATE_FLAG_AP_STARTED = 1, WIFI_MANAGER_STATE_FLAG_UDP_SOCKET_OPEN = 2,
       WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN = 4 };
enum { WIFI_MANAGER_EVENT_ERROR = 1 };
enum { WIFI_MANAGER_SECURITY_MODE_OPEN = 0,
       WIFI_MANAGER_SECURITY_MODE_WPA_AUTO_WITH_PASS_PHRASE = 3 };
typedef union { uint32_t Val; uint8_t v[4]; } ip_t;
typedef struct {
    char ssid[33]; uint8_t passKey[65]; uint8_t passKeyLength; bool ssidHidden;
    int securityMode; ip_t ipAddr, ipMask, gateway; uint16_t tcpPort;
} settings_t;
typedef struct { int serverSocket; } tcp_t;
typedef struct {
    uint16_t eventFlags; settings_t *pWifiSettings; tcp_t *pTcpServerContext;
    int udpServerSocket, wdrvHandle, bssCtx, authCtx;
} instance_t;
static settings_t gSettings;
static tcp_t gTcp;
static instance_t gInst;
static instance_t *pInstance = &gInst;

static volatile bool gApplyInProgress;
static volatile TickType_t gApplyInProgressDeadlineTick;

static void SetEventFlag(uint16_t *f, uint16_t b) { *f |= b; }
static void ResetEventFlag(uint16_t *f, uint16_t b) { *f &= (uint16_t)~b; }
static bool GetEventFlagStatus(uint16_t f, uint16_t b) { return (f & b) != 0; }
static int gErrors;
static void SendEvent(int e) { if (e == WIFI_MANAGER_EVENT_ERROR) gErrors++; }

/* The WINC driver: every call succeeds, APStart as told. */
#define WDRV_WINC_STATUS_OK 0
#define WDRV_WINC_CID_2_4G_CH1 1
#define WDRV_WINC_BSSCtxSetDefaults(...) 0
#define WDRV_WINC_BSSCtxSetSSID(...) 0
#define WDRV_WINC_BSSCtxSetChannel(...) 0
#define WDRV_WINC_BSSCtxSetSSIDVisibility(...) 0
#define WDRV_WINC_AuthCtxSetOpen(...) 0
#define WDRV_WINC_AuthCtxSetWPA(...) 0
#define WDRV_WINC_IPDHCPServerConfigure(h, ip, mask, cb) ((void)(ip), 0)
#define WDRV_WINC_SocketRegisterEventCallback(...) ((void)0)
#define WDRV_WINC_APStop(...) ((void)0)
static int gApStartResult;
#define WDRV_WINC_APStart(...) gApStartResult
static uint32_t inet_addr(const char *s) { return s[0] == '0' ? 0u : 0x0101A8C0u; }

static bool CloseUdpSocket(int *s) { *s = -1; return true; }
static bool OpenUdpSocket(int *s) { *s = 7; return true; }
static void wifi_tcp_server_CloseSocket(void) { gTcp.serverSocket = -1; }
static void wifi_tcp_server_OpenSocket(uint16_t p) { (void)p; gTcp.serverSocket = 0; }
#define RESET_TCP_SOCKET_OPEN(p) \
    ResetEventFlag(&(p)->eventFlags, WIFI_MANAGER_STATE_FLAG_TCP_SOCKET_OPEN)
#define ANCHOR_LISTEN_SOCKET_OPEN_TICK() ((void)0)

%(sites)s

static int fails;
static void expect(const char *site, const char *what, bool ok) {
    printf("%%s %%s: %%s\n", ok ? "ok  " : "FAIL", site, what);
    if (!ok) fails++;
}

static void run(const char *site, void (*start)(void), int apStart) {
    memset(&gInst, 0, sizeof gInst);
    memset(&gSettings, 0, sizeof gSettings);
    gSettings.ipAddr.Val = 0x0101A8C0u;
    gInst.pWifiSettings = &gSettings;
    gInst.pTcpServerContext = &gTcp;
    gApStartResult = apStart;
    gErrors = 0;
    gApplyInProgress = true;               /* the APPLY that got us here */
    gApplyInProgressDeadlineTick = 30000u;
    start();
    const bool up = GetEventFlagStatus(gInst.eventFlags, WIFI_MANAGER_STATE_FLAG_AP_STARTED);
    if (apStart == WDRV_WINC_STATUS_OK) {
        expect(site, "B1 the AP is up", up && gErrors == 0);
        expect(site, "B1 the next APPLY is accepted", !gApplyInProgress);
        expect(site, "B1 the deadline is cleared", gApplyInProgressDeadlineTick == 0u);
    } else {
        expect(site, "B2 a failed start reports ERROR", !up && gErrors == 1);
        expect(site, "B2 a failed start keeps the gate closed",
               gApplyInProgress && gApplyInProgressDeadlineTick == 30000u);
    }
}

int main(void) {
%(runs)s
    printf("%%d failure(s)\n", fails);
    return fails ? 1 : 0;
}
"""


def check(text, workdir):
    """-> (ok, output). Refused propagates."""
    code = strip_comments(text)
    probs, sites, runs = [], [], []
    found = list(STARTED.finditer(code))
    if len(found) != 2:
        probs.append("expected 2 sites that set AP_STARTED, found %d: a new one "
                     "needs a look" % len(found))
    for n, m in enumerate(found):
        # Mark this one site, so enclosing_block can find it.
        marked = code[:m.start()] + "/*SITE*/" + code[m.start():]
        block = enclosing_block(marked, "/*SITE*/", "AP_STARTED site %d" % (n + 1))
        name = "REINIT" if "WDRV_WINC_APStop" in block else "INIT"
        sites.append("static void site_%d(void) { do %s while (0); }" % (n, block))
        for result in (0, -1):
            runs.append('    run("%s", site_%d, %d);' % (name, n, result))
        if not RELEASE.search(block):
            probs.append("%s: no gate release, deadline first and flag second"
                         % name)
    rc, out = compile_run(SCAFFOLD % dict(sites="\n".join(sites),
                                          runs="\n".join(runs)),
                          workdir, "check_ap_start")
    for p in probs:
        out += "FAIL P %s\n" % p
    if not probs:
        out += "ok   P source pins\n"
    return rc == 0 and not probs, out


GATE = ("                gApplyInProgressDeadlineTick = 0;\n"
        "                gApplyInProgress = false;\n")


def mutants(text):
    """(label, text): each release dropped, each reversed, each moved to a
    place where a failed start reaches it too."""
    n = text.count(GATE)
    if n != 2:
        raise Refused("expected the gate release at 2 AP sites, found %d" % n)
    swapped = "\n".join(reversed(GATE.rstrip("\n").split("\n"))) + "\n"
    at = [m.start() for m in re.finditer(re.escape(GATE), text)]
    for k, pos in enumerate(at, 1):
        head, tail = text[:pos], text[pos + len(GATE):]
        yield "site %d does not release the gate" % k, head + tail
        yield "site %d clears the flag before the deadline" % k, head + swapped + tail
        start = head.rindex("if (WDRV_WINC_STATUS_OK != WDRV_WINC_APStart(")
        yield ("site %d releases before the start is known to work" % k,
               head[:start] + GATE + head[start:] + tail)


def self_test():
    base = read(WM)
    work = tempfile.mkdtemp(prefix="check_ap_gate_")
    fails = 0
    try:
        ok, out = check(base, work)
        print("baseline (the real source): %s" % ("ok" if ok else "FAIL"))
        if not ok:
            print(out)
            fails += 1
        for label, text in mutants(base):
            mok, mout = check(text, work)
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
    work = tempfile.mkdtemp(prefix="check_ap_gate_")
    try:
        ok, out = check(read(WM), work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    sys.stdout.write(out)
    print("check_ap_start_releases_apply_gate: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Refused as exc:
        sys.stderr.write("REFUSED: %s\n" % exc)
        sys.exit(2)
