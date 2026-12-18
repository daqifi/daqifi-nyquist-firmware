#!/usr/bin/env python3
"""#1576: a client that keeps getting SCPI errors during a stream must not
flood SYSTem:LOG?.

Each transport's libscpi error callback (SCPI_USB_Error in UsbCdc.c,
SCPI_TCP_Error in wifi_tcp_server.c) logged one line per error. A client that
polled during a stream without reading SYSTem:ERRor? wrote one line per refused
command, plus one per -350 queue overflow, and pushed every other line out of
the 64-entry ring.

This cuts both callbacks and Streaming_IsActiveAnyInterface() out of the
firmware verbatim, compiles them against a logger that records every line and
keeps the LOG_E_SESSION one-shot bits as Logger.c does, and requires:

  idle         one line per error on each transport (SYSTem:LOG? is where a
               user reads what a refused command was), with the code and text
  mid-stream   on each of the four streaming interfaces, 10 errors on USB and
               10 on WiFi make exactly ONE line between them, naming the first
  next stream  the one-shot re-arms at stream start: one more line
  in-band      the #1353 not-echoed path is unchanged: one line per stream

then runs the same scenarios on mutants, the first being main's code, and
requires each of them to fail.

Usage: check_1576_scpi_error_log.py
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, '../../firmware/src'))
FILES = {
    'usb': os.path.join(SRC, 'services/UsbCdc/UsbCdc.c'),
    'tcp': os.path.join(SRC, 'services/wifi_services/wifi_tcp_server.c'),
    'stream': os.path.join(SRC, 'services/streaming.c'),
}
PARTS = (
    ('usb', 'SCPI_USB_Error', r'^static int SCPI_USB_Error\(.*?^\}\n'),
    ('tcp', 'SCPI_TCP_Error', r'^static int SCPI_TCP_Error\(.*?^\}\n'),
    ('stream', 'Streaming_IsActiveAnyInterface',
     r'^bool Streaming_IsActiveAnyInterface\(void\) \{.*?^\}\n'),
)

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct scpi_t scpi_t;
typedef struct { size_t (*write)(scpi_t *, const char *, size_t); } scpi_interface_t;
struct scpi_t { const scpi_interface_t *interface; };
typedef enum { StreamingInterface_USB = 0, StreamingInterface_WiFi = 1,
               StreamingInterface_SD = 2, StreamingInterface_UsbAndSd = 3 } StreamingInterface;
typedef struct { bool IsEnabled; StreamingInterface ActiveInterface; } StreamingRuntimeConfig;
static StreamingRuntimeConfig streamCfg;
static StreamingRuntimeConfig *gpRuntimeConfigStream = &streamCfg;

enum { LOG_SESSION_INBAND_ERROR_QUIET = 0, LOG_SESSION_SCPI_ERROR_MIDSTREAM = 1 };
static uint32_t oneShot;          /* gSessionOneShot */
static char lines[64][160];
static unsigned nLines;
static void record(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void record(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (nLines < 64) vsnprintf(lines[nLines], sizeof lines[0], fmt, ap);
    nLines++;
    va_end(ap);
}
#define LOG_E(...) record(__VA_ARGS__)
#define LOG_E_SESSION(bit, ...) do { \
        if (!(oneShot & (1u << (bit)))) { oneShot |= 1u << (bit); record(__VA_ARGS__); } \
    } while (0)

static bool echoAllowed = true;   /* Streaming_Begin*ErrorEcho's answer */
static unsigned exits;
static bool Streaming_BeginUsbErrorEcho(bool *counted) { *counted = echoAllowed; return echoAllowed; }
static bool Streaming_BeginWifiErrorEcho(bool *counted) { *counted = echoAllowed; return echoAllowed; }
static void Streaming_ExitGatedCommand(void) { exits++; }
static const char *SCPI_ErrorLineLead(scpi_t *c) { (void)c; return ""; }
static size_t SCPI_WriteFraming(scpi_t *c, const char *d, size_t n) { (void)c; (void)d; return n; }
static const char *SCPI_ErrorTranslate(int_fast16_t e) {
    return e == -221 ? "Settings conflict" : e == -350 ? "Queue overflow" : "Other";
}
static size_t wireWrite(scpi_t *c, const char *d, size_t n) { (void)c; (void)d; return n; }
static const scpi_interface_t iface = { wireWrite };
static scpi_t ctx = { &iface };
'''

MAIN = r'''
static int fails;
#define REQUIRE(cond, ...) do { if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static void reset(void) { nLines = 0; }
static void newStream(StreamingInterface i) {
    streamCfg.IsEnabled = true; streamCfg.ActiveInterface = i;
    oneShot = 0;   /* Streaming_ClearStats() -> Logger_ResetSessionOneShots() */
}

int main(void) {
    /* idle: one line per error on each transport, naming it */
    streamCfg.IsEnabled = false; oneShot = 0; reset();
    for (int k = 0; k < 5; k++) { SCPI_USB_Error(&ctx, -221); SCPI_TCP_Error(&ctx, -350); }
    REQUIRE(nLines == 10, "idle: %u lines for 10 errors, want 10", nLines);
    REQUIRE(nLines >= 2 && strstr(lines[0], "-221") && strstr(lines[0], "Settings conflict")
            && strstr(lines[1], "-350"), "idle: lines do not name the error: '%s' / '%s'",
            lines[0], nLines > 1 ? lines[1] : "");

    /* mid-stream, every interface: one line between both transports */
    static const StreamingInterface ifs[] = { StreamingInterface_USB, StreamingInterface_WiFi,
                                              StreamingInterface_SD, StreamingInterface_UsbAndSd };
    for (unsigned i = 0; i < 4; i++) {
        newStream(ifs[i]); reset();
        for (int k = 0; k < 10; k++) { SCPI_USB_Error(&ctx, -221); SCPI_TCP_Error(&ctx, -350); }
        REQUIRE(nLines == 1, "mid-stream (interface %u): %u lines for 20 errors, want 1", i, nLines);
        REQUIRE(nLines >= 1 && strstr(lines[0], "-221"),
                "mid-stream (interface %u): the line does not name the first error: '%s'", i, lines[0]);
    }

    /* the next stream re-arms it; stopping returns to one line per error */
    newStream(StreamingInterface_SD); reset();
    SCPI_TCP_Error(&ctx, -350); SCPI_USB_Error(&ctx, -221);
    REQUIRE(nLines == 1 && strstr(lines[0], "-350"), "next stream: %u lines, want 1 naming -350", nLines);
    streamCfg.IsEnabled = false; reset();
    SCPI_USB_Error(&ctx, -221); SCPI_USB_Error(&ctx, -221);
    REQUIRE(nLines == 2, "after the stream: %u lines for 2 errors, want 2", nLines);

    /* #1353's not-echoed path: unchanged, one line per stream */
    newStream(StreamingInterface_USB); reset(); echoAllowed = false;
    for (int k = 0; k < 5; k++) { SCPI_USB_Error(&ctx, -221); }
    REQUIRE(nLines == 1 && strstr(lines[0], "not echoed"), "in-band: %u lines, want 1 'not echoed'", nLines);
    echoAllowed = true;

    /* err 0 is libscpi's internal "no error": never a line */
    streamCfg.IsEnabled = false; reset();
    SCPI_USB_Error(&ctx, 0); SCPI_TCP_Error(&ctx, 0);
    REQUIRE(nLines == 0, "err 0: %u lines, want 0", nLines);

    printf(fails ? "%d failure(s)\n" : "OK\n", fails);
    return fails ? 1 : 0;
}
'''

# The guard both sites carry, and what main had in its place.
GUARD_HEAD = '        if (Streaming_IsActiveAnyInterface()) {\n'
MAIN_LINE = '        LOG_E("SCPI Error %d: %s\\r\\n", (int32_t) err, err_str);\n'
GUARD_RE = re.compile(r'        /\* #1576:.*?\n        \}\n', re.S)


def to_main(code):
    """Both callbacks as they were on main: one LOG_E per error, always."""
    old = '        // Also log to our Logger so errors appear in SYST:LOG?\n' + MAIN_LINE
    out, n = GUARD_RE.subn(lambda m: old, code)
    return out if n == 2 else None


def only(code, which, old, new):
    """Apply old->new inside one callback only."""
    name = {'usb': 'SCPI_USB_Error', 'tcp': 'SCPI_TCP_Error'}[which]
    m = re.search(r'^static int %s\(.*?^\}\n' % name, code, re.M | re.S)
    if not m or old not in m.group(0):
        return None
    return code[:m.start()] + m.group(0).replace(old, new, 1) + code[m.end():]


MUTANTS = (
    ('main: one line per error, always', to_main),
    ('USB guard gone', lambda c: only(c, 'usb', GUARD_HEAD, '        if (0) {\n')),
    ('WiFi guard gone', lambda c: only(c, 'tcp', GUARD_HEAD, '        if (0) {\n')),
    ('USB logs once ever, idle too', lambda c: only(c, 'usb', GUARD_HEAD, '        if (1) {\n')),
    ('WiFi logs once ever, idle too', lambda c: only(c, 'tcp', GUARD_HEAD, '        if (1) {\n')),
    ('mid-stream line per error', lambda c: c.replace(
        'LOG_E_SESSION(LOG_SESSION_SCPI_ERROR_MIDSTREAM,', 'LOG_E(', 2)
        if c.count('LOG_E_SESSION(LOG_SESSION_SCPI_ERROR_MIDSTREAM,') == 2 else None),
    ('one bit per transport', lambda c: only(c, 'tcp', 'LOG_SESSION_SCPI_ERROR_MIDSTREAM',
                                             'LOG_SESSION_INBAND_ERROR_QUIET + 2')),
    ('stream test reads the interface', lambda c: c.replace(
        'return (cfg != NULL) && cfg->IsEnabled;',
        'return (cfg != NULL) && cfg->IsEnabled && cfg->ActiveInterface != StreamingInterface_SD;')
        if 'return (cfg != NULL) && cfg->IsEnabled;' in c else None),
    ('stream test always false', lambda c: c.replace(
        'return (cfg != NULL) && cfg->IsEnabled;', 'return (cfg != NULL) && false;')
        if 'return (cfg != NULL) && cfg->IsEnabled;' in c else None),
)


def extract():
    """(code, '') -- the three functions verbatim, LF -- or (None, why)."""
    code = ''
    for key, name, pattern in PARTS:
        with open(FILES[key], encoding='utf-8', newline='') as f:
            src = f.read().replace('\r\n', '\n')
        found = re.findall(pattern, src, re.M | re.S)
        if len(found) != 1:
            return None, '%s: %s found %d times, not once' % (FILES[key], name, len(found))
        code += found[0]
    # Streaming_IsActiveAnyInterface first, so the callbacks see it declared.
    i = code.index('bool Streaming_IsActiveAnyInterface')
    return code[i:] + code[:i], ''


def run(code):
    """(ok, output). A compile failure is reported as such, never as a pass."""
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w') as f:
            f.write(PRE + code + MAIN)
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall', '-Werror',
                            '-Wno-unused-function', '-o', exe, c], capture_output=True, text=True)
        if r.returncode:
            return None, 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True, timeout=30)
        return r.returncode == 0, r.stdout


def main():
    code, why = extract()
    if why:
        print('check_1576_scpi_error_log: ' + why)
        return 1
    ok, out = run(code)
    if ok is not True:
        print('check_1576_scpi_error_log: the firmware fails:\n' + out)
        return 1
    bad = []
    for name, mutate in MUTANTS:
        m = mutate(code)
        if m is None or m == code:
            bad.append('%s: does not apply' % name)
            continue
        mok, mout = run(m)
        if mok is None:
            bad.append('%s: %s' % (name, mout))
        elif mok:
            bad.append('%s: SURVIVED' % name)
    if bad:
        print('check_1576_scpi_error_log: mutants:\n  ' + '\n  '.join(bad))
        return 1
    print('check_1576_scpi_error_log: OK (%d mutants killed)' % len(MUTANTS))
    return 0


if __name__ == '__main__':
    sys.exit(main())
