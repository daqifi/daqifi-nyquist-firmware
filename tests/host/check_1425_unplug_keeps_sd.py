#!/usr/bin/env python3
"""#1425: pulling the USB cable must not end a session that records to SD.

The transport-down auto-stop (#397) ends a session once every output it uses
has been down for the grace time. With INTerface 0 and SD logging on it looked
at USB alone, so a pulled cable ended the recording after 60 s.

streaming.c is not host-compilable, so this takes
Streaming_AllConfiguredTransportsDead() out of it verbatim, compiles it against
stubs and runs every output and up/down state, below and at the grace time, and
an output that comes back in between.

Usage:  check_1425_unplug_keeps_sd.py <streaming.c>
        check_1425_unplug_keeps_sd.py --self-test <streaming.c>
"""
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, run_main

FUNC = re.compile(r'^static bool Streaming_AllConfiguredTransportsDead\(.*?^\}\n',
                  re.M | re.S)
# #1526 r7: the down-time helper the function uses.
DOWN = re.compile(r'^static TickType_t Streaming_DownTicks\(.*?^\}\n', re.M | re.S)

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
static TickType_t now_, gTransportDownSinceUsb, gTransportDownSinceWifi, gTransportDownSinceSd;
static const uint32_t gTransportGraceSec = 60;
static bool gSdExpectedThisSession, usbUp, wifiUp, sdUp;
static TickType_t xTaskGetTickCount(void) { return now_; }
static bool UsbCdc_IsConfigured(void) { return usbUp; }
static bool wifi_manager_IsWiFiConnected(void) { return wifiUp; }
static bool wifi_tcp_server_HasActiveClient(void) { return wifiUp; }
static bool sd_card_manager_IsWriteReady(void) { return sdUp; }
'''

MAIN = r'''
static int bad;
static void one(int itf, bool logs, bool usb, bool wifi, bool sd, bool blip) {
    StreamingRuntimeConfig cfg = { (StreamingInterface)itf };
    gTransportDownSinceUsb = gTransportDownSinceWifi = gTransportDownSinceSd = 0;
    gSdExpectedThisSession = logs;
    /* does any output this session uses still work? */
    bool works = itf == StreamingInterface_WiFi ? wifi
               : itf == StreamingInterface_USB ? (usb || (logs && sd))
               : itf == StreamingInterface_SD ? sd : (usb || sd);
    for (now_ = 1000; now_ <= 1000 + 130000; now_ += 1000) {
        bool back = blip && now_ == 31000;       /* everything works for a moment */
        usbUp = usb || back; wifiUp = wifi || back; sdUp = sd || back;
        TickType_t since = (blip && now_ >= 32000) ? 32000 : 1000;
        bool want = !works && !back && now_ - since >= 60000;
        bool got = Streaming_AllConfiguredTransportsDead(&cfg);
        if (got != want) {
            printf("interface %d, SD logging %d, USB %d, WiFi %d, SD %d, blip %d, "
                   "at %u ms: stop %d, expected %d\n", itf, logs, usb, wifi, sd, blip,
                   (unsigned)now_, got, want);
            bad = 1;
            return;
        }
    }
}
/* #1526 r7: an output first seen down at tick 0 (0 is the "up" value of the
 * trackers) is down for 0 ticks, not ~49 days; and a down time that runs
 * across the tick wrap is still measured right. */
static void at_wrap(int itf, TickType_t start) {
    StreamingRuntimeConfig cfg = { (StreamingInterface)itf };
    gTransportDownSinceUsb = gTransportDownSinceWifi = gTransportDownSinceSd = 0;
    gSdExpectedThisSession = false;
    usbUp = wifiUp = sdUp = false;
    for (TickType_t t = 0; t <= 130000; t += 1000) {
        now_ = start + t;
        /* marked at tick 0 the tracker holds 1, so the grace ends one tick
         * late; skip that one boundary step rather than pin it */
        if (start == 0 && t == 60000) continue;
        bool want = t >= 60000;
        bool got = Streaming_AllConfiguredTransportsDead(&cfg);
        if (got != want) {
            printf("interface %d, all down from tick %u, at +%u ms: stop %d, "
                   "expected %d\n", itf, (unsigned)start, (unsigned)t, got, want);
            bad = 1;
            return;
        }
    }
}
int main(void) {
    for (int itf = 0; itf < 4; itf++)
        for (int m = 0; m < 32; m++)
            one(itf, m & 1, m & 2, m & 4, m & 8, m & 16);
    for (int itf = 0; itf < 4; itf++) {
        at_wrap(itf, 0);
        at_wrap(itf, (TickType_t)0 - 30000u);
    }
    return bad;
}
'''

SD_TOO = ('(cfg->ActiveInterface == StreamingInterface_USB &&\n'
          '                     gSdExpectedThisSession)')
MUTANTS = (
    ('cable out ends the recording', SD_TOO, 'false'),
    ('USB alone never stops', SD_TOO, '(cfg->ActiveInterface == StreamingInterface_USB)'),
    ('SD logging counted for WiFi', SD_TOO, 'gSdExpectedThisSession'),
    ('a dead card is ignored', 'if (wantSd)   allDead = allDead && sdDead;', ';'),
    ('down from tick 0 reads as ~49 days',
     '((since == 1U) && (now == 0U)) ? 0U : ', ''),
    ('the SD down time is not wrap-safe',
     'sdDead = (Streaming_DownTicks(gTransportDownSinceSd, now) >= graceTicks);',
     'sdDead = ((now - gTransportDownSinceSd) >= graceTicks);'),
    ('the USB down time is not wrap-safe',
     'usbDead = (Streaming_DownTicks(gTransportDownSinceUsb, now) >= graceTicks);',
     'usbDead = ((now - gTransportDownSinceUsb) >= graceTicks);'),
    ('the WiFi down time is not wrap-safe',
     'wifiDead = (Streaming_DownTicks(gTransportDownSinceWifi, now) >= graceTicks);',
     'wifiDead = ((now - gTransportDownSinceWifi) >= graceTicks);'),
    ('an output that came back still counts as down',
     'gTransportDownSinceSd = 0;\n            }\n        } else', '}\n        } else'),
)


def check(src):
    """'' when every state behaves, else what went wrong."""
    src = src.replace('\r\n', '\n')
    funcs = FUNC.findall(src)
    if len(funcs) != 1:
        return 'Streaming_AllConfiguredTransportsDead() found %d times, not once' % len(funcs)
    down = DOWN.findall(src)
    if len(down) != 1:
        return 'Streaming_DownTicks() found %d times, not once' % len(down)
    return run_c(PRE + down[0] + funcs[0] + MAIN)


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: a session that records to SD outlives the USB cable'))
