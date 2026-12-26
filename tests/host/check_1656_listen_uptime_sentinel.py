#!/usr/bin/env python3
"""#1656: a tick anchor taken at tick 0 must never sit one tick ahead of now.

Two anchors in wifi_manager.c had this shape: the listen-socket uptime, and
its sibling, the APPLY teardown-demotion window (found by the #1656 audit).

wifi_manager.c keeps the tick the TCP listen socket opened in
gListenSocketOpenTick, with 0 meaning "closed", and
wifi_manager_GetListenSocketUptimeSec() returns (now - openTick) / tick rate.
ANCHOR_LISTEN_SOCKET_OPEN_TICK() used to store 1 for a socket opened at tick 0
(once per 2^32 ms), which put the anchor one tick AHEAD of now: an uptime read
in that same tick computed 0 - 1, which wraps, and reported 4,294,967 s. The
fix stores the tick before, (TickType_t)-1, as #1654 did for the streaming
down-since trackers, so the reading is at most one tick high.

wifi_manager.c is not host-compilable, so this takes the macro and the getter
out of it verbatim and compiles them with a settable tick. It checks:
  - opened at tick 0: the socket reads as open (not 0 = closed), and the
    uptime read at ticks 0, 1, 999, 1000, 1999 and 61000 is within one tick
    of the true value;
  - control: opened at an ordinary tick, the uptime is exact;
  - control: opened 1 s before the counter wraps and read 1 s after, 2 s;
  - control: closed (anchor 0) reads 0.

The teardown window: ArmApplyTeardownDeadline() (since #945 r1, through
ArmTeardownWindow()) stored 1 for an arm at tick
0, so IsWithinApplyTeardownWindow() in that same tick computed 0 - 1, read
the 2 s window as expired and disarmed it, and the teardown's own disconnect
was then logged and counted as a real link loss. It checks:
  - armed at tick 0: inside the window at ticks 0 (twice), 1 and 1998, and
    still armed after each; outside it at 2000, and disarmed after;
  - control: armed at an ordinary tick, inside at +1999 and outside at +2000;
  - control: no APPLY in flight leaves it disarmed.

Usage:  check_1656_listen_uptime_sentinel.py <wifi_manager.c>
        check_1656_listen_uptime_sentinel.py --self-test <wifi_manager.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

MACRO = re.compile(r'^#define ANCHOR_LISTEN_SOCKET_OPEN_TICK\(\)(?:[^\n]*\\\n)*[^\n]*\n',
                   re.M)
ARMTW = re.compile(r'^static inline void ArmTeardownWindow\(void\) \{.*?^\}\n',
                   re.M | re.S)
ARM = re.compile(r'^static inline void ArmApplyTeardownDeadline\(void\) \{.*?^\}\n',
                 re.M | re.S)
WINDOW = re.compile(r'^static inline bool IsWithinApplyTeardownWindow\(void\) \{.*?^\}\n',
                    re.M | re.S)
GETTER = re.compile(r'^uint32_t wifi_manager_GetListenSocketUptimeSec\(void\) \{.*?^\}\n',
                    re.M | re.S)

PRE = r'''
#include <stdint.h>
#include <stdio.h>
typedef uint32_t TickType_t;
#define configTICK_RATE_HZ 1000u
static TickType_t now_;
static TickType_t xTaskGetTickCount(void) { return now_; }
static volatile TickType_t gListenSocketOpenTick = 0;
#include <stdbool.h>
#define pdMS_TO_TICKS(x) (x)
#define WIFI_APPLY_TEARDOWN_WINDOW_MS 2000u
static volatile bool gApplyInProgress;
static volatile TickType_t gApplyTeardownStartTick = 0;
static void StaLinkEpisodeAbandon(void) { }
'''

MAIN = r'''
/* true uptime in whole seconds is (now - open) / 1000; allow one tick high */
static int within(uint32_t got, TickType_t openedAt, TickType_t at) {
    uint32_t lo = (uint32_t)((TickType_t)(at - openedAt) / configTICK_RATE_HZ);
    uint32_t hi = (uint32_t)((TickType_t)(at - openedAt + 1u) / configTICK_RATE_HZ);
    return got == lo || got == hi;
}
int main(void) {
    int bad = 0;
    static const TickType_t reads[] = { 0u, 1u, 999u, 1000u, 1999u, 61000u };
    /* the defect: opened at tick 0 */
    now_ = 0u;
    ANCHOR_LISTEN_SOCKET_OPEN_TICK();
    if (gListenSocketOpenTick == 0u) {
        printf("opened at tick 0 stored 0, which reads as closed\n");
        bad = 1;
    }
    for (unsigned i = 0; i < sizeof reads / sizeof reads[0]; i++) {
        now_ = reads[i];
        uint32_t got = wifi_manager_GetListenSocketUptimeSec();
        if (!within(got, 0u, now_)) {
            printf("opened at tick 0, read at tick %u: %u s\n",
                   (unsigned)now_, (unsigned)got);
            bad = 1;
        }
    }
    /* control: an ordinary open tick is exact */
    now_ = 5000u;
    ANCHOR_LISTEN_SOCKET_OPEN_TICK();
    now_ = 65000u;
    if (wifi_manager_GetListenSocketUptimeSec() != 60u) {
        printf("opened at tick 5000, read at 65000: %u s, not 60\n",
               (unsigned)wifi_manager_GetListenSocketUptimeSec());
        bad = 1;
    }
    /* control: open across the counter wrap */
    now_ = 0xFFFFFC18u;              /* 1 s before the wrap */
    ANCHOR_LISTEN_SOCKET_OPEN_TICK();
    now_ = 1000u;                    /* 1 s after it */
    if (wifi_manager_GetListenSocketUptimeSec() != 2u) {
        printf("opened 1 s before the wrap, read 1 s after: %u s, not 2\n",
               (unsigned)wifi_manager_GetListenSocketUptimeSec());
        bad = 1;
    }
    /* the sibling: the APPLY teardown window armed at tick 0 */
    gApplyInProgress = true;
    now_ = 0u;
    ArmApplyTeardownDeadline();
    static const TickType_t inside[] = { 0u, 0u, 1u, 1998u };
    for (unsigned i = 0; i < sizeof inside / sizeof inside[0]; i++) {
        now_ = inside[i];
        if (!IsWithinApplyTeardownWindow() || gApplyTeardownStartTick == 0u) {
            printf("teardown window armed at tick 0: outside or disarmed at tick %u\n",
                   (unsigned)now_);
            bad = 1;
        }
    }
    now_ = 2000u;
    if (IsWithinApplyTeardownWindow() || gApplyTeardownStartTick != 0u) {
        printf("teardown window armed at tick 0: still inside or armed at tick 2000\n");
        bad = 1;
    }
    /* control: an ordinary arm tick */
    now_ = 7000u;
    ArmApplyTeardownDeadline();
    now_ = 8999u;
    if (!IsWithinApplyTeardownWindow()) {
        printf("teardown window armed at 7000: outside at 8999\n");
        bad = 1;
    }
    now_ = 9000u;
    if (IsWithinApplyTeardownWindow()) {
        printf("teardown window armed at 7000: inside at 9000\n");
        bad = 1;
    }
    /* control: no APPLY in flight never arms */
    gApplyInProgress = false;
    now_ = 0u;
    ArmApplyTeardownDeadline();
    if (gApplyTeardownStartTick != 0u || IsWithinApplyTeardownWindow()) {
        printf("teardown window armed with no APPLY in flight\n");
        bad = 1;
    }
    /* control: closed reads 0 */
    gListenSocketOpenTick = 0u;
    now_ = 123456u;
    if (wifi_manager_GetListenSocketUptimeSec() != 0u) {
        printf("closed read %u s, not 0\n",
               (unsigned)wifi_manager_GetListenSocketUptimeSec());
        bad = 1;
    }
    return bad;
}
'''

MUTANTS = (
    ('anchor one tick ahead at tick 0 (sentinel 1)',
     '(_t == 0) ? (TickType_t)-1 : _t;', '(_t == 0) ? 1 : _t;'),
    ('tick 0 stored as closed',
     '(_t == 0) ? (TickType_t)-1 : _t;', '_t;'),
    ('closed sentinel not honoured',
     'if (openTick == 0) return 0;', ';'),
    ('uptime in ticks, not seconds',
     'return (uint32_t)(elapsed / configTICK_RATE_HZ);', 'return (uint32_t)elapsed;'),
    ('teardown anchor one tick ahead at tick 0 (sentinel 1)',
     'start = (TickType_t)-1;  // 0 is the disarmed sentinel', 'start = 1;  // 0 is the disarmed sentinel'),
    ('teardown arm at tick 0 stored as disarmed',
     'start = (TickType_t)-1;  // 0 is the disarmed sentinel', 'start = 0;  // 0 is the disarmed sentinel'),
    ('teardown window never self-disarms',
     'gApplyTeardownStartTick = 0;  // disarm; prevents', ';  // disarm; prevents'),
    ('teardown arms without an APPLY in flight',
     '    if (gApplyInProgress) {\n        ArmTeardownWindow();', '    if (1) {\n        ArmTeardownWindow();'),
)


def check(src):
    """'' when every state behaves, else what went wrong."""
    src = src.replace('\r\n', '\n')
    parts = []
    for name, rx in (('ANCHOR_LISTEN_SOCKET_OPEN_TICK()', MACRO),
                     ('wifi_manager_GetListenSocketUptimeSec()', GETTER),
                     ('ArmTeardownWindow()', ARMTW),
                     ('ArmApplyTeardownDeadline()', ARM),
                     ('IsWithinApplyTeardownWindow()', WINDOW)):
        found = rx.findall(src)
        if len(found) != 1:
            return '%s found %d times, not once' % (name, len(found))
        parts.append(found[0])
    return run_c(PRE + ''.join(parts) + MAIN)


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: a listen socket opened at tick 0 reads its true uptime, '
                      'and a teardown window armed at tick 0 stays armed'))
