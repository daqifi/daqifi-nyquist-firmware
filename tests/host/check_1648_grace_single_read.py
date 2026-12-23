#!/usr/bin/env python3
"""#1648: a STATS:CLEar mid-check must not make a transport read as dead.

Streaming_AllConfiguredTransportsDead() keeps one down-since tick per
transport; Streaming_ClearStats() (SYSTem:STReam:STATS:CLEar) zeroes all three
from the SCPI task. The function used to read a down transport's tracker
twice, once to arm it and once for the elapsed time, so a clear between the
two reads measured now - 0, the whole uptime: a transport down for one second
read as dead, which auto-stops the session (#397).

streaming.c is not host-compilable, so this takes the function out of it
verbatim and compiles it with every tracker behind an accessor that zeroes the
tracker just before its k-th access in a call, for every k: a clear landing
between any two reads. A transport down for one second must never read as
dead, whichever read the clear lands before. Two controls keep that from
passing vacuously: with no clear, a transport down past the grace time is dead,
and a tracker armed by one call is still armed at the next.

Arming at tick 0 (once per 2^32 ms) must not put the tracker ahead of now:
the old sentinel 1 made now - since = 0 - 1 wrap, so the arming pass, and any
later pass in that same tick, read as dead. Two passes at tick 0, then 1 s,
then past the grace.

Usage:  check_1648_grace_single_read.py <streaming.c>
        check_1648_grace_single_read.py --self-test <streaming.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

FUNC = re.compile(r'^static bool Streaming_AllConfiguredTransportsDead\(.*?^\}\n',
                  re.M | re.S)

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t TickType_t;
typedef enum { StreamingInterface_USB = 0, StreamingInterface_WiFi = 1,
               StreamingInterface_SD = 2, StreamingInterface_UsbAndSd = 3 } StreamingInterface;
typedef struct { StreamingInterface ActiveInterface; } StreamingRuntimeConfig;
#define pdMS_TO_TICKS(x) (x)
#define LOG_I(...) ((void)0)
static TickType_t now_;
static const uint32_t gTransportGraceSec = 60;
static bool gSdExpectedThisSession;
static TickType_t xTaskGetTickCount(void) { return now_; }
static bool UsbCdc_IsConfigured(void) { return false; }
static bool wifi_manager_IsWiFiConnected(void) { return false; }
static bool wifi_tcp_server_HasActiveClient(void) { return false; }
static bool sd_card_manager_IsWriteReady(void) { return false; }
/* Every access to a tracker goes through tracker(): access number clearAt
 * (counted from 1 within one call) first sees the tracker zeroed, as a
 * Streaming_ClearStats() from the SCPI task landing just before it would. */
static volatile TickType_t trk[3];
static int accesses[3], clearAt[3];
static volatile TickType_t *tracker(int i) {
    if (++accesses[i] == clearAt[i]) trk[i] = 0;
    return &trk[i];
}
#define gTransportDownSinceUsb  (*tracker(0))
#define gTransportDownSinceWifi (*tracker(1))
#define gTransportDownSinceSd   (*tracker(2))
'''

MAIN = r'''
static const char *NAME[3] = { "USB", "WiFi", "SD" };
static bool call(int itf) {
    StreamingRuntimeConfig cfg = { (StreamingInterface)itf };
    for (int i = 0; i < 3; i++) accesses[i] = 0;
    return Streaming_AllConfiguredTransportsDead(&cfg);
}
int main(void) {
    int bad = 0;
    gSdExpectedThisSession = false;
    for (int t = 0; t < 3; t++) {        /* interface t uses transport t alone */
        /* control 1: no clear, down past the grace time -> dead */
        clearAt[t] = 0; now_ = 10000000u; trk[t] = now_ - 61000u;
        if (!call(t)) { printf("%s: down 61 s with no clear did not read as dead\n", NAME[t]); bad = 1; }
        /* control 2: armed by one call, still armed at the next */
        trk[t] = 0; now_ = 5000000u; (void)call(t);
        now_ += 61000u;
        if (!call(t)) { printf("%s: armed 61 s ago did not read as dead (tracker not kept)\n", NAME[t]); bad = 1; }
        /* the defect: down for 1 s, a clear before access k, for every k */
        for (int k = 1; k <= 6; k++) {
            clearAt[t] = k; now_ = 10000000u; trk[t] = now_ - 1000u;
            if (call(t)) {
                printf("%s: down 1 s, cleared before access %d, read as dead "
                       "(elapsed measured from 0)\n", NAME[t], k);
                bad = 1;
            }
        }
        /* arming at tick 0: two passes in that tick, then 1 s, then the grace */
        clearAt[t] = 0; trk[t] = 0; now_ = 0u;
        if (call(t)) { printf("%s: armed at tick 0, read as dead at once (0 - 1 wrapped)\n", NAME[t]); bad = 1; }
        if (trk[t] == 0u) { printf("%s: not armed at tick 0\n", NAME[t]); bad = 1; }
        if (call(t)) { printf("%s: armed at tick 0, dead on a second pass in tick 0\n", NAME[t]); bad = 1; }
        now_ = 1000u;
        if (call(t)) { printf("%s: armed at tick 0, dead 1 s later\n", NAME[t]); bad = 1; }
        now_ = 61001u;
        if (!call(t)) { printf("%s: armed at tick 0, not dead 61 s later\n", NAME[t]); bad = 1; }
        clearAt[t] = 0;
    }
    return bad;
}
'''

MUTANTS = tuple(
    ('%s tracker read twice' % n,
     '%sDead = ((now - since) >= graceTicks);' % n.lower(),
     '%sDead = ((now - gTransportDownSince%s) >= graceTicks);' % (n.lower(), n))
    for n in ('Usb', 'Wifi', 'Sd')
) + tuple(
    ('%s tracker never armed' % n, 'gTransportDownSince%s = since;' % n, ';')
    for n in ('Usb', 'Wifi', 'Sd')
) + tuple(
    # one site each: the arm and its store are the two lines that name it
    ('%s arms at tick 0 ahead of now (sentinel 1)' % n,
     '(now == 0) ? (TickType_t)-1 : now;\n' + ' ' * 16 + 'gTransportDownSince%s = since;' % n,
     '(now == 0) ? 1 : now;\n' + ' ' * 16 + 'gTransportDownSince%s = since;' % n)
    for n in ('Usb', 'Wifi', 'Sd')
)


def check(src):
    """'' when every state behaves, else what went wrong."""
    funcs = FUNC.findall(src.replace('\r\n', '\n'))
    if len(funcs) != 1:
        return 'Streaming_AllConfiguredTransportsDead() found %d times, not once' % len(funcs)
    return run_c(PRE + funcs[0] + MAIN)


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: a STATS:CLEar between the tracker reads cannot make a '
                      'transport read as dead'))
