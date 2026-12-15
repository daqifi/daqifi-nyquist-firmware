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
int main(void) {
    for (int itf = 0; itf < 4; itf++)
        for (int m = 0; m < 32; m++)
            one(itf, m & 1, m & 2, m & 4, m & 8, m & 16);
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
    ('an output that came back still counts as down',
     'gTransportDownSinceSd = 0;\n            }\n        } else', '}\n        } else'),
)


def check(src):
    """'' when every state behaves, else what went wrong."""
    funcs = FUNC.findall(src.replace('\r\n', '\n'))
    if len(funcs) != 1:
        return 'Streaming_AllConfiguredTransportsDead() found %d times, not once' % len(funcs)
    return run_c(PRE + funcs[0] + MAIN)


if __name__ == '__main__':
    sys.exit(run_main(sys.argv[1:], __doc__, check, MUTANTS,
                      'ok: a session that records to SD outlives the USB cable'))
