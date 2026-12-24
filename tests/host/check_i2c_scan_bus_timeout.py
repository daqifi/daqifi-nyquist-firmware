#!/usr/bin/env python3
"""I2C:SCAN? answers with an error when the bus times out during the sweep.

A device that holds the bus stops the sweep at that address. The scan recovered
the bus and then returned the addresses found so far, often none, with OK: the
same answer as a healthy bus with nothing on it. I2C:TRANsfer? already reports
the same timeout as an error.

UserI2c.c and SCPILAN.c are not host-compilable, so this takes UserI2c_Scan()
and SCPI_I2cScan() out of them verbatim and runs the command against a stubbed
bus: healthy with and without devices, and hung at the first, a middle and the
last address.

Usage:  check_i2c_scan_bus_timeout.py [--self-test] <UserI2c.c> <SCPILAN.c>
"""
import os
import re
import subprocess
import sys
import tempfile

PRE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { char reply[1024]; int replies, errors; } scpi_t;
typedef enum { SCPI_RES_OK = 1, SCPI_RES_ERR = -1 } scpi_result_t;
typedef enum { I2C_XFER_OK = 0, I2C_XFER_NACK, I2C_XFER_TIMEOUT } I2cXferResult_t;
#define SCPI_RESPONSE_BUF_SIZE 2048
#define USER_I2C_MAX_SCAN_DEVICES 112u
#define portMAX_DELAY 0
static bool gEnabled = true;
static int gI2cMutex, locks, buffers, recoveries, hungAt;
static const uint8_t *devices;
static int i2c_Mutex(void) { return 0; }
#define xSemaphoreTake(m, t) ((void)(m), locks++)
#define xSemaphoreGive(m) ((void)(m), locks--)
static void i2c_BusRecover(void) { recoveries++; }
static I2cXferResult_t i2c_XferLocked(uint8_t a, const uint8_t *w, uint16_t wn, uint8_t *r, uint16_t rn) {
    (void)w; (void)wn; (void)r; (void)rn;
    if (a == hungAt) return I2C_XFER_TIMEOUT;
    return a != 0 && strchr((const char *)devices, a) ? I2C_XFER_OK : I2C_XFER_NACK;
}
static uint8_t buf_[SCPI_RESPONSE_BUF_SIZE];
static uint8_t *SCPI_ResponseBuf_Take(void) { buffers++; return buf_; }
static void SCPI_ResponseBuf_Give(void) { buffers--; }
static bool spi_RejectTrailingParam(scpi_t *c) { (void)c; return false; }
static bool UserI2c_IsEnabled(void) { return gEnabled; }
static void SCPI_ExecutionError(scpi_t *c, const char *why) { (void)why; c->errors++; }
static void SCPI_ResultMnemonic(scpi_t *c, const char *s) {
    snprintf(c->reply, sizeof c->reply, "%s", s);
    c->replies++;
}
'''

MAIN = r'''
int main(void) {
    static const struct { const char *devices; int hungAt; const char *reply; } T[] = {
        { "", 0, "" }, { "\x08\x20\x77", 0, "0x08,0x20,0x77" },
        { "", 0x08, NULL }, { "\x08\x50", 0x20, NULL }, { "\x08", 0x77, NULL },
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
        scpi_t c = { "", 0, 0 };
        bool hung = T[i].hungAt != 0;
        devices = (const uint8_t *)T[i].devices;
        hungAt = T[i].hungAt;
        recoveries = 0;
        scpi_result_t res = SCPI_I2cScan(&c);
        bool ok = hung ? res == SCPI_RES_ERR && c.errors == 1 && c.replies == 0
                       : res == SCPI_RES_OK && c.errors == 0 && c.replies == 1 && !strcmp(c.reply, T[i].reply);
        if (ok && recoveries == hung && locks == 0 && buffers == 0) continue;
        printf("bus hung at 0x%02X (0 = never): result %d, %d error(s), %d reply(ies) \"%s\", "
               "%d recovery(ies), %d lock(s) and %d buffer(s) kept\n",
               T[i].hungAt, res, c.errors, c.replies, c.reply, recoveries, locks, buffers);
        bad = 1;
    }
    return bad;
}
'''

MUTANTS = (
    ('the timeout is not passed on, as before the fix',
     'if (err) { *err = "I2C: scan stopped by a bus timeout (bus recovered)"; }', ''),
    ('the bus is not recovered', 'i2c_BusRecover();   /* hung bus', '/* hung bus'),
    ('the reply buffer is kept after an error',
     'SCPI_ResponseBuf_Give();\n        SCPI_ExecutionError(context, err);',
     'SCPI_ExecutionError(context, err);'),
)


def check(src):
    """'' when the command behaves, else what went wrong."""
    code = []
    for name in (r'uint8_t UserI2c_Scan', r'scpi_result_t SCPI_I2cScan'):
        funcs = re.findall(r'^%s\([^)]*\) \{.*?^\}\n' % name, src, re.M | re.S)
        if len(funcs) != 1:
            return '%s() found %d times, not once' % (name, len(funcs))
        code += funcs
    with tempfile.TemporaryDirectory() as tmp:
        c, exe = os.path.join(tmp, 'uut.c'), os.path.join(tmp, 'uut')
        with open(c, 'w', encoding='utf-8') as f:
            f.write(PRE + '\n'.join(code) + MAIN)
        r = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall', '-o', exe, c],
                           capture_output=True, text=True)
        if r.returncode:
            return 'does not compile:\n' + r.stderr
        r = subprocess.run([exe], capture_output=True, text=True)
        return '' if r.returncode == 0 else 'wrong behaviour:\n' + r.stdout


def self_test(src):
    control = check(src)
    failed = ['the unchanged source fails: ' + control] if control else []
    for name, old, new in MUTANTS:
        why = check(src.replace(old, new)) if old in src else 'nothing to change'
        # Only wrong behaviour counts: a mutant that does not build proves nothing.
        if not why.startswith('wrong behaviour'):
            failed.append('%s: %s' % (name, why or 'not caught'))
    for line in failed:
        print('FAIL', line)
    print('self-test: %d mutants, %d problems' % (len(MUTANTS), len(failed)))
    return 1 if failed else 0


def main(argv):
    paths = [a for a in argv if a != '--self-test']
    if len(paths) != 2:
        print(__doc__)
        return 2
    src = ''
    for path in paths:
        with open(path, encoding='utf-8') as f:
            src += f.read()
    if '--self-test' in argv:
        return self_test(src)
    why = check(src)
    print('FAIL ' + why if why else 'ok: a bus timeout during I2C:SCAN? is an error, not a short list')
    return 1 if why else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
