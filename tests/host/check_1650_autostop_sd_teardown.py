#!/usr/bin/env python3
"""#1650: the #397 transport auto-stop must end the SD recording as STOP does.

The auto-stop (streaming_Task, when every configured transport has been down
past the grace) cleared IsEnabled and called Streaming_Stop(), which does not
touch the SD manager. The SD teardown lived only in the STOP command, so after
an auto-stop the manager stayed in WRITE with its file open: the sub-sector
tail of the ring was never written, the manifest never finished, and SD
commands answered busy until a STOP.

The claim-checked teardown now lives once, in the SD manager
(sd_card_manager_RequestStreamingLogTeardown), and both the STOP body and the
auto-stop call it. This check:

  * compiles that function and its predicate out of sd_card_manager.c and
    drives them: a streaming log is claimed (mode NONE) and its close requested
    exactly once, OUTSIDE the critical section; a benchmark's plain write, a
    disabled card, a non-WRITE mode or a second caller are left alone;
  * reads the auto-stop branch of streaming.c: it requests the teardown after
    Streaming_Stop() and before it leaves the branch;
  * reads SCPIInterface.c: the STOP body requests it through the same function,
    and waits for the close whoever claimed it -- its own claim OR one the
    auto-stop made first (sd_card_manager_StreamingLogClosePending, audit r1):
    a STOP that skipped the wait returned at once and the next SD command
    answered busy;
  * drives that pending flag: set by a claim and only by a claim, false once the
    manager is idle, and reset by the next arm of any operation.

Usage:  check_1650_autostop_sd_teardown.py <firmware/src/services>
        check_1650_autostop_sd_teardown.py --self-test <firmware/src/services>
"""
import os
import re
import sys

from check_1425_usb_never_blocks_sd import run_c, self_test

FILES = ('sd_card_services/sd_card_manager.c', 'streaming.c', 'SCPI/SCPIInterface.c')
MARK = '\n/*@@ %s @@*/\n'

FUNCS = re.compile(r'^static inline bool sd_StreamingLogArmedUnlocked\(.*?'
                   r'^bool sd_card_manager_RequestStreamingLogTeardown\(.*?^\}\n',
                   re.M | re.S)
AUTOSTOP = re.compile(r'if \(Streaming_AllConfiguredTransportsDead\(pRunTimeStreamConf\)\) \{'
                      r'(.*?)goto iter_done;', re.S)
PENDING = re.compile(r'^bool sd_card_manager_StreamingLogClosePending\(void\) \{.*?^\}\n',
                     re.M | re.S)
ARM_RESET = re.compile(r'if \(pSettings->mode != SD_CARD_MANAGER_MODE_NONE\) \{\s*'
                       r'gStreamingLogClosePending = false;\s*\}')
STOP_WAIT = re.compile(r'const bool claimedHere = ownedSdLoggingSession &&\s*'
                       r'sd_card_manager_RequestStreamingLogTeardown\(pSDCardRuntimeConfig\);\s*'
                       r'if \(claimedHere \|\| sd_card_manager_StreamingLogClosePending\(\)\) \{\s*'
                       r'\{\s*int idleWait = 0;\s*while \(!sd_card_manager_IsIdle\(\)')
COMMENT = re.compile(r'/\*.*?\*/|//[^\n]*', re.S)

PRE = r'''
#include <stdbool.h>
#include <stdio.h>
typedef enum { SD_CARD_MANAGER_MODE_NONE, SD_CARD_MANAGER_MODE_READ,
               SD_CARD_MANAGER_MODE_WRITE } sd_card_manager_mode_t;
typedef struct { bool enable; sd_card_manager_mode_t mode; } sd_card_manager_settings_t;
static volatile bool gWriteSessionIsStreamingLog;
static volatile bool gStreamingLogClosePending;
static bool idle;
static bool sd_card_manager_IsIdle(void) { return idle; }
static int nest, updates, critAtUpdate;
static sd_card_manager_mode_t modeAtUpdate;
#define taskENTER_CRITICAL() (nest++)
#define taskEXIT_CRITICAL() (nest--)
static bool sd_card_manager_UpdateSettings(sd_card_manager_settings_t *s) {
    updates++; modeAtUpdate = s->mode; critAtUpdate = nest; return true;
}
'''

MAIN = r'''
static int bad;
static void expect(int ok, const char *what) { if (!ok) { printf("%s\n", what); bad = 1; } }
static bool req(sd_card_manager_settings_t *s) {
    updates = 0; critAtUpdate = -1;
    return sd_card_manager_RequestStreamingLogTeardown(s);
}
int main(void) {
    sd_card_manager_settings_t s = { true, SD_CARD_MANAGER_MODE_WRITE };
    gWriteSessionIsStreamingLog = true;
    expect(sd_card_manager_StreamingLogArmed(&s), "a streaming log does not read as armed");
    expect(req(&s), "a streaming log was not claimed");
    expect(s.mode == SD_CARD_MANAGER_MODE_NONE, "the claim did not set mode NONE");
    expect(updates == 1, "the close was not requested exactly once");
    expect(modeAtUpdate == SD_CARD_MANAGER_MODE_NONE, "the close was requested with a live mode");
    expect(critAtUpdate == 0, "the close was requested inside the critical section");
    expect(nest == 0, "critical sections unbalanced");
    expect(gStreamingLogClosePending, "a claim did not mark the close pending");
    expect(sd_card_manager_StreamingLogClosePending(), "a running claimed close does not read as pending");
    idle = true;
    expect(!sd_card_manager_StreamingLogClosePending(), "a finished close still reads as pending");
    idle = false;
    expect(!req(&s) && updates == 0, "a second caller claimed it again");
    gStreamingLogClosePending = false;
    expect(!sd_card_manager_StreamingLogArmed(&s), "a claimed log still reads as armed");

    s.mode = SD_CARD_MANAGER_MODE_WRITE; gWriteSessionIsStreamingLog = false;
    expect(!sd_card_manager_StreamingLogArmed(&s), "a benchmark write reads as a streaming log");
    expect(!req(&s) && updates == 0 && s.mode == SD_CARD_MANAGER_MODE_WRITE,
           "a benchmark's plain write was torn down");
    gWriteSessionIsStreamingLog = true; s.enable = false;
    expect(!req(&s) && updates == 0, "a disabled card was torn down");
    s.enable = true; s.mode = SD_CARD_MANAGER_MODE_READ;
    expect(!req(&s) && updates == 0 && s.mode == SD_CARD_MANAGER_MODE_READ,
           "a non-WRITE mode was torn down");
    expect(!req(NULL) && updates == 0, "NULL was not refused");
    expect(!gStreamingLogClosePending, "a refused claim marked a close pending");
    expect(!sd_card_manager_StreamingLogArmed(NULL), "NULL reads as armed");
    expect(nest == 0, "critical sections unbalanced");
    return bad;
}
'''


def join(srcs):
    return ''.join(MARK % name + text for name, text in zip(FILES, srcs))


def split(src):
    parts = re.split(r'\n/\*@@ (\S+) @@\*/\n', src)
    return dict(zip(parts[1::2], parts[2::2]))


def wrong(why):
    return 'wrong behaviour:\n' + why


def check(src):
    """'' when the teardown behaves and both stop paths use it."""
    f = split(src.replace('\r\n', '\n'))
    if set(f) != set(FILES):
        return 'expected the three sources, got %r' % sorted(f)
    funcs = FUNCS.findall(f[FILES[0]])
    if len(funcs) != 1:
        return 'the predicate and teardown found %d times, not once' % len(funcs)
    pending = PENDING.findall(f[FILES[0]])
    if len(pending) != 1:
        return 'the close-pending query found %d times, not once' % len(pending)
    why = run_c(PRE + funcs[0] + pending[0] + MAIN)
    if why:
        return why
    branches = AUTOSTOP.findall(f['streaming.c'])
    if len(branches) != 1:
        return 'the auto-stop branch found %d times, not once' % len(branches)
    body = COMMENT.sub('', branches[0])
    stop = body.find('Streaming_Stop();')
    req = body.find('sd_card_manager_RequestStreamingLogTeardown(')
    if stop < 0:
        return 'the auto-stop branch no longer calls Streaming_Stop()'
    if req < 0:
        return wrong('the auto-stop does not request the SD teardown')
    if req < stop:
        return wrong('the auto-stop requests the SD teardown before Streaming_Stop()')
    if 'BOARDRUNTIME_SD_CARD_SETTINGS' not in body[req:]:
        return wrong('the auto-stop tears down something other than the SD settings')
    scpi = COMMENT.sub('', f['SCPI/SCPIInterface.c'])
    if len(re.findall(r'\bsd_card_manager_RequestStreamingLogTeardown\(', scpi)) != 1:
        return wrong('the STOP body does not request the teardown through the '
                     'shared function, exactly once')
    if len(STOP_WAIT.findall(scpi)) != 1:
        return wrong('the STOP body does not wait for a close the auto-stop claimed '
                     '(claimedHere || sd_card_manager_StreamingLogClosePending())')
    if len(ARM_RESET.findall(COMMENT.sub('', f[FILES[0]]))) != 1:
        return wrong('arming an operation does not end the pending close')
    return ''


MUTANTS = (
    ('auto-stop leaves the log open',
     '(void)sd_card_manager_RequestStreamingLogTeardown(\n'
     '                    BoardRunTimeConfig_Get(BOARDRUNTIME_SD_CARD_SETTINGS));', ';'),
    ('STOP claims on its own again',
     'sd_card_manager_RequestStreamingLogTeardown(pSDCardRuntimeConfig);',
     'sd_card_manager_StreamingLogArmed(pSDCardRuntimeConfig);'),
    ('STOP waits only for its own claim (audit r1)',
     'if (claimedHere || sd_card_manager_StreamingLogClosePending()) {',
     'if (claimedHere) {'),
    ('a claim does not mark the close pending',
     '        gStreamingLogClosePending = true;\n', ''),
    ('a finished close still reads as pending',
     'return gStreamingLogClosePending && !sd_card_manager_IsIdle();',
     'return gStreamingLogClosePending;'),
    ('arming an operation leaves the close pending',
     '            gStreamingLogClosePending = false;\n        }\n', '        }\n'),
    ('a benchmark write counts as the log',
     '(sd->mode == SD_CARD_MANAGER_MODE_WRITE) &&\n           gWriteSessionIsStreamingLog;',
     '(sd->mode == SD_CARD_MANAGER_MODE_WRITE);'),
    ('a disabled card counts', 'return (sd != NULL) && sd->enable &&', 'return (sd != NULL) &&'),
    ('no claim store', '        sd->mode = SD_CARD_MANAGER_MODE_NONE;\n        gStreamingLogClosePending = true;',
     '        gStreamingLogClosePending = true;'),
    ('close requested for anyone', 'if (mine) {\n        /* Outside', 'if (1) {\n        /* Outside'),
    ('claim reported for anyone', '        (void)sd_card_manager_UpdateSettings(sd);\n    }\n    return mine;',
     '        (void)sd_card_manager_UpdateSettings(sd);\n    }\n    return true;'),
    ('close requested inside the critical section',
     '    taskEXIT_CRITICAL();\n    if (mine) {\n        /* Outside',
     '    if (mine) {\n        (void)sd_card_manager_UpdateSettings(sd);\n    }\n'
     '    taskEXIT_CRITICAL();\n    if (0) {\n        /* Outside'),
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
            srcs.append(f.read().replace('\r\n', '\n'))
    src = join(srcs)
    if selftest:
        return self_test(src, check, MUTANTS)
    why = check(src)
    print('FAIL ' + why if why else
          'ok: the auto-stop and STOP end the SD recording through one teardown')
    return 1 if why else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
