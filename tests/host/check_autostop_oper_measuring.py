#!/usr/bin/env python3
"""STATus:OPERation bit 4 (measuring) must end with the #397 auto-stop.

The auto-stop (streaming_Task, every configured transport down past the grace)
ends the session without a STOP command, and nothing cleared OPER_MEASURING:
STAT:OPER:COND? answered 16 with nothing running until somebody sent a STOP.
The next START then made no 0->1 change, so its event was not latched either.

Compiles the shipped code -- the OPER helpers and both query wrappers, START's
stop-the-previous-session block and its register publish (SCPIInterface.c), and
the auto-stop branch (streaming.c) -- against the real libscpi register code,
and drives START -> auto-stop -> query on both SCPI contexts.

Usage:  check_autostop_oper_measuring.py <firmware/src>
        check_autostop_oper_measuring.py --self-test <firmware/src>
"""
import os
import re
import subprocess
import sys
import tempfile

from check_1425_usb_never_blocks_sd import self_test

FILES = ('services/SCPI/SCPIInterface.c', 'services/streaming.c')
LIBSCPI = 'libraries/scpi/libscpi'
SPLIT = '\n/*@@ streaming.c @@*/\n'

# What is copied out of SCPIInterface.c, in this order; each must match once.
DEFINES = re.compile(r'^#define OPER_\w+ .*\n', re.M)
SCPI_PARTS = (
    ('helpers', re.compile(r'^static void SCPI_SetOperBitsLocked\(.*?'
                           r'^static void SCPI_ClearOperBits\(.*?^\}\n', re.M | re.S)),
    ('queries', re.compile(r'^static void SCPI_SyncOperSdBitLocked\(void\) \{.*?'
                           r'^static scpi_result_t SCPI_OperEventQ\(.*?^\}\n', re.M | re.S)),
    ('clear', re.compile(r'^static void SCPI_ClearStreamingOperBits\('
                         r'StreamingRuntimeConfig \*cfg\) \{.*?^\}\n', re.M | re.S)),
    ('stop_old', re.compile(r'^    bool stoppedSdLoggingSession = false;\n.*?'
                            r'(?=^    /\* #848: the point of no return)', re.M | re.S)),
    ('publish', re.compile(r'^    // Update STATus:OPERation condition register\n.*?'
                           r'(?=^    return SCPI_RES_OK;)', re.M | re.S)),
)
AUTOSTOP = re.compile(r'^        if \(Streaming_AllConfiguredTransportsDead\('
                      r'pRunTimeStreamConf\)\) \{.*?^            goto iter_done;\n        \}\n',
                      re.M | re.S)

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "scpi/scpi.h"
typedef enum { SD_CARD_MANAGER_MODE_NONE, SD_CARD_MANAGER_MODE_WRITE } sd_card_manager_mode_t;
typedef struct { bool enable; sd_card_manager_mode_t mode; } sd_card_manager_settings_t;
typedef struct { volatile bool IsEnabled; volatile uint32_t Running; } StreamingRuntimeConfig;
typedef struct { scpi_t scpiContext; } UsbCdcData_t;
typedef struct { struct { scpi_t scpiContext; } client; } wifi_tcp_server_context_t;
enum { BOARDRUNTIME_SD_CARD_SETTINGS, BOARDRUNTIME_STREAMING_CONFIGURATION };
#define QUES_BIT_TRANSPORT_DOWN (1u << 12)
#define LOG_E(...) ((void)gTransportGraceSec)
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)

static StreamingRuntimeConfig cfg;
static sd_card_manager_settings_t sd;
static UsbCdcData_t usbCtx;
static wifi_tcp_server_context_t wifiCtx;
static uint32_t gQuesBits;
static unsigned gTransportGraceSec = 60;
static bool allDead, lockHeld;

static void *BoardRunTimeConfig_Get(int what) {
    return what == BOARDRUNTIME_SD_CARD_SETTINGS ? (void *)&sd : (void *)&cfg;
}
static UsbCdcData_t *UsbCdc_GetSettings(void) { return &usbCtx; }
static wifi_tcp_server_context_t *wifi_manager_GetTcpServerContext(void) { return &wifiCtx; }
static bool Streaming_IsActiveOnNonWifiInterface(void) { return cfg.IsEnabled; }
static bool sd_card_manager_StartupDirFull(void) { return false; }
static bool sd_card_manager_StartupDiskFull(void) { return false; }
static bool sd_card_manager_WriteIsStreamingLog(void) { return true; }
static bool sd_card_manager_IsIdle(void) { return sd.mode == SD_CARD_MANAGER_MODE_NONE; }
static bool sd_card_manager_RequestStreamingLogTeardown(sd_card_manager_settings_t *s) {
    s->mode = SD_CARD_MANAGER_MODE_NONE;
    return true;
}
static bool Streaming_AllConfiguredTransportsDead(StreamingRuntimeConfig *c) { (void)c; return allDead; }
static void Streaming_Stop(void) { cfg.Running = 0; }
static void Streaming_UpdateState(void) { cfg.Running = cfg.IsEnabled; }

static int bad;
static void expect(int ok, const char *what) { if (!ok) { printf("%s\n", what); bad = 1; } }
/* The status mutex is not recursive: a nested take would hang the board. */
static bool SCPI_StatusLock_Take(void) {
    expect(!lockHeld, "the status lock was taken twice");
    lockHeld = true;
    return true;
}
static void SCPI_StatusLock_Give(bool held) { (void)held; lockHeld = false; }

static int32_t reply;
size_t SCPI_ResultInt32(scpi_t *c, int32_t v) { (void)c; reply = v; return 1; }
/* Only for the *CLS/*ESE/*IDN? handlers that share ieee488.c; never called. */
void SCPI_ErrorClear(scpi_t *c) { (void)c; }
scpi_bool_t SCPI_ParamInt32(scpi_t *c, int32_t *v, scpi_bool_t m) { (void)c; (void)v; (void)m; return FALSE; }
size_t SCPI_ResultCharacters(scpi_t *c, const char *d, size_t n) { (void)c; (void)d; return n; }
'''

DRIVER = r'''
/* An accepted START: SCPI_StartStreamingClaimed's own blocks around the arm. */
static void start(bool sdLoggingRequested) {
    StreamingRuntimeConfig *pRunTimeStreamConfig = &cfg;
    sd_card_manager_settings_t *pSDCardSettings = &sd;
@stop_old@
    (void)stoppedSdLoggingSession;
    sd.enable = sdLoggingRequested;
    sd.mode = sdLoggingRequested ? SD_CARD_MANAGER_MODE_WRITE : SD_CARD_MANAGER_MODE_NONE;
    cfg.IsEnabled = true;
    Streaming_UpdateState();
@publish@
}

/* One pass of streaming_Task. */
static void streamingPass(bool dead) {
    StreamingRuntimeConfig *pRunTimeStreamConf = &cfg;
    allDead = dead;
@autostop@
iter_done:
    return;
}

static int32_t cond(scpi_t *c) { SCPI_OperConditionQ(c); return reply; }
static int32_t event(scpi_t *c) { SCPI_OperEventQ(c); return reply; }

int main(void) {
    scpi_t *usb = &usbCtx.scpiContext, *wifi = &wifiCtx.client.scpiContext;

    expect(cond(usb) == 0, "idle: COND? is not 0");
    start(true);
    streamingPass(false);
    expect(cond(usb) == (OPER_MEASURING | OPER_SD_LOGGING), "streaming: COND? does not say measuring + SD logging");
    expect(event(usb) == (OPER_MEASURING | OPER_SD_LOGGING), "START did not latch its events");
    expect(event(usb) == 0, "EVENt? did not clear on read");
    cfg.IsEnabled = false;
    expect(cond(usb) == OPER_MEASURING, "COND? dropped measuring while the timer still runs");
    cfg.IsEnabled = true; cfg.Running = 0;
    expect((cond(usb) & OPER_MEASURING) != 0, "COND? dropped measuring in START's arm window");
    cfg.Running = 1;

    streamingPass(true);
    expect(!cfg.IsEnabled && !cfg.Running, "the auto-stop did not stop");
    expect((cond(usb) & OPER_MEASURING) == 0, "auto-stopped: COND? still says measuring (USB)");
    expect((cond(wifi) & OPER_MEASURING) == 0, "auto-stopped: COND? still says measuring (WiFi)");
    start(false);
    expect((event(usb) & OPER_MEASURING) != 0, "START after an auto-stop did not latch measuring");

    /* The same, with nobody asking between the auto-stop and the START. */
    streamingPass(true);
    start(false);
    expect((event(usb) & OPER_MEASURING) != 0,
           "START after an auto-stop nobody queried did not latch measuring");
    expect(cond(usb) == OPER_MEASURING, "the new session does not read as measuring");

    /* A START over a live session is not a new measuring event. */
    (void)event(usb);
    start(false);
    expect(event(usb) == 0, "a START over a live session latched a new event");

    /* EVENt? after an auto-stop keeps an event nobody has read. */
    streamingPass(true);
    (void)event(wifi);
    start(false);
    streamingPass(true);
    expect((event(wifi) & OPER_MEASURING) != 0, "the auto-stop lost a latched event");
    return bad;
}
'''


def build(src):
    """(C program, '') from the two sources, or (None, why)."""
    scpi, _, streaming = src.replace('\r\n', '\n').partition(SPLIT)
    part = {}
    for name, pat in SCPI_PARTS:
        hits = pat.findall(scpi)
        if len(hits) != 1:
            return None, '%s found %d times, not once' % (name, len(hits))
        part[name] = hits[0]
    hits = AUTOSTOP.findall(streaming)
    if len(hits) != 1:
        return None, 'the auto-stop branch found %d times, not once' % len(hits)
    part['autostop'] = hits[0]
    driver = re.sub(r'^@(\w+)@$', lambda m: part[m.group(1)], DRIVER, flags=re.M)
    return (PRE + ''.join(DEFINES.findall(scpi)) + part['helpers'] + part['queries']
            + part['clear'] + driver), ''


def run_c(prog, lib):
    """Compile with the real libscpi registers and run; '' when it exits 0."""
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w', encoding='utf-8') as f:
            f.write(prog)
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall',
                            '-I' + os.path.join(lib, 'inc'), '-o', exe, c,
                            os.path.join(lib, 'src', 'ieee488.c')],
                           capture_output=True, text=True)
        if r.returncode:
            return 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True)
        return '' if r.returncode == 0 else 'wrong behaviour:\n' + r.stdout


MUTANTS = (
    ('COND? does not sync measuring', '    SCPI_SyncOperMeasuringLocked();\n', ''),
    ('the sync clears over a live session',
     '    if (!live) {\n        SCPI_ClearOperBitsLocked(OPER_MEASURING);',
     '    if (1) {\n        SCPI_ClearOperBitsLocked(OPER_MEASURING);'),
    ('the sync ignores Running',
     'live = cfg->IsEnabled || cfg->Running;', 'live = cfg->IsEnabled;'),
    ('the sync ignores IsEnabled',
     'live = cfg->IsEnabled || cfg->Running;', 'live = cfg->Running;'),
    ('START keeps the bits of an auto-stopped session',
     '    } else {\n        /* The last session may',
     '    } else if (0) {\n        /* The last session may'),
    ('the sync takes the status lock again',
     '        SCPI_ClearOperBitsLocked(OPER_MEASURING);',
     '        SCPI_ClearOperBits(OPER_MEASURING);'),
)


def main(argv):
    selftest = '--self-test' in argv
    paths = [a for a in argv if a != '--self-test']
    if len(paths) != 1:
        print(__doc__)
        return 2
    srcs = []
    for name in FILES:
        with open(os.path.join(paths[0], name), encoding='utf-8', newline='') as f:
            srcs.append(f.read())

    def check(src):
        prog, why = build(src)
        return why if prog is None else run_c(prog, os.path.join(paths[0], LIBSCPI))

    src = SPLIT.join(srcs)
    if selftest:
        return self_test(src, check, MUTANTS)
    why = check(src)
    print('FAIL ' + why if why else
          'ok: STATus:OPERation measuring ends with the transport auto-stop')
    return 1 if why else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
