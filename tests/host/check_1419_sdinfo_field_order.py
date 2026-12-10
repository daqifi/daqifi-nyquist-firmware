#!/usr/bin/env python3
"""#1419: SYST:STOR:SD:INFO? must END with CrcOn,Resyncs.

Released daqifi-core builds confirm SD:PROTect by reading this reply from the
END (`SdCardOperations.TryReadCardCrcMode`): the quoted OEM/ProductName fields
are the card's own text and may hold a comma, so the last field must parse as
an unsigned integer (the resync count) and the one before it is the CRC flag.
#1359 appended CapacityBytes after them, which made that reader take the
resync count as the CRC flag.

This runs the REAL reply format -- the `snprintf(...)` call inside
SCPI_StorageSDInfo, extracted verbatim from SCPIStorageSD.c by balanced
parentheses over comment- and literal-masked text -- compiled with gcc against
stand-in values for the variables it names. Each reply is then judged two ways:

  1. core_parse(): a line-for-line port of TryReadCardCrcMode (daqifi-core
     main, src/Daqifi.Core/Device/SdCard/SdCardOperations.cs). It must return
     the CRC flag that was put in.
  2. the full order: the last three fields are CapacityBytes, CrcOn, Resyncs,
     so the capacity is still reported (the #1359 acceptance) and sits where
     the wiki row says.

Cases cover CRC on and off with 0, 1 and 7 resyncs -- 0 and 1 are exactly the
values the #1419 order misread as "off" and "on" -- and an OEM/ProductName that
contains commas, the reason the reader works from the end.

--self-test additionally applies three mutants to the extracted call and
requires each to be rejected: #1359's order (capacity last), CRC and resyncs
swapped, and the capacity argument removed.

Exit 0 = pinned. Exit 1 = a finding, printed. Exit 2 = could not extract or
build (never a pass).
"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hash_function as hf          # noqa: E402

SRC = os.path.join(HERE, '..', '..', 'firmware', 'src', 'services', 'SCPI',
                   'SCPIStorageSD.c')
SIG = 'scpi_result_t SCPI_StorageSDInfo('
CALL_HEAD = 'snprintf(result, SCPI_RESPONSE_BUF_SIZE,'
CAPACITY = 31914983424          # > 2^32, so a narrowed conversion shows


class Refused(Exception):
    pass


def read(path):
    with open(path, 'r', encoding='utf-8', errors='strict') as fh:
        return fh.read().replace('\r\n', '\n')


def snprintf_call(src):
    """The `snprintf(...)` expression in SCPI_StorageSDInfo, verbatim."""
    body = hf.extract(src, SIG)
    if body is None:
        raise Refused('no definition of SCPI_StorageSDInfo in %s' % SRC)
    masked = hf.mask(body)
    if len(masked) != len(body):
        raise Refused('mask changed the length; offsets would not line up')
    at = masked.find(CALL_HEAD)
    if at < 0 or masked.find(CALL_HEAD, at + 1) >= 0:
        raise Refused('need exactly one %r in SCPI_StorageSDInfo' % CALL_HEAD)
    i = at + len('snprintf')
    depth = 0
    while i < len(masked):
        if masked[i] == '(':
            depth += 1
        elif masked[i] == ')':
            depth -= 1
            if depth == 0:
                return body[at:i + 1]
        i += 1
    raise Refused('unbalanced snprintf call')


PROGRAM = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define SCPI_RESPONSE_BUF_SIZE 256
int main(int argc, char **argv) {
    (void)argc;
    char result[SCPI_RESPONSE_BUF_SIZE];
    uint8_t mid = 27;
    const char *oid = argv[1];
    const char *pnm = argv[2];
    uint8_t prv_major = 8, prv_minor = 0;
    uint32_t psn = 1234567890u;
    uint16_t mdt_year = 2023;
    uint8_t mdt_month = 7;
    bool crcOn = argv[3][0] == '1';
    uint32_t resyncs = (uint32_t)strtoul(argv[4], NULL, 10);
    uint64_t capBytes = (uint64_t)strtoull(argv[5], NULL, 10);
    int len = @@CALL@@;
    if (len < 0 || len >= SCPI_RESPONSE_BUF_SIZE) return 3;
    fputs(result, stdout);
    return 0;
}
'''

CASES = [  # oid, pnm, crcOn, resyncs
    ('SM', 'EC2QT', 1, 0),
    ('SM', 'EC2QT', 0, 0),
    ('SM', 'EC2QT', 1, 1),
    ('SM', 'EC2QT', 0, 1),
    ('SM', 'EC2QT', 1, 7),
    ('S,', 'E,2Q,', 1, 0),      # commas inside the card's own text
    ('S,', 'E,2Q,', 0, 7),
]


def build(call, workdir, tag):
    src = os.path.join(workdir, 'sdinfo_%s.c' % tag)
    exe = os.path.join(workdir, 'sdinfo_%s' % tag)
    with open(src, 'w', encoding='utf-8') as fh:
        fh.write(PROGRAM.replace('@@CALL@@', call).replace(
            '#include <string.h>', '#include <string.h>\n#include <stdlib.h>'))
    cp = subprocess.run([os.environ.get('CC', 'gcc'), '-std=c11', '-Wall',
                         '-Wextra', '-Werror=format', '-o', exe, src],
                        capture_output=True, text=True)
    if cp.returncode != 0:
        raise Refused('compile failed (%s):\n%s' % (tag, cp.stderr[-2000:]))
    return exe


def core_parse(lines):
    """daqifi-core's TryReadCardCrcMode, ported. Returns True/False/None."""
    for line in reversed(lines):
        fields = line.strip().split(',')
        last = fields[-1].strip()
        if len(fields) < 8 or not last.isdigit():
            continue
        flag = fields[-2].strip()
        if flag == '1':
            return True
        if flag == '0':
            return False
    return None


def judge(exe):
    """Problems for one build, [] when every case holds."""
    problems = []
    for oid, pnm, crc, rs in CASES:
        rp = subprocess.run([exe, oid, pnm, str(crc), str(rs), str(CAPACITY)],
                            capture_output=True, text=True, timeout=30)
        reply = rp.stdout
        if rp.returncode != 0:
            problems.append('crc=%d resyncs=%d: format failed rc=%d'
                            % (crc, rs, rp.returncode))
            continue
        got = core_parse([reply])
        if got is not bool(crc):
            problems.append('crc=%d resyncs=%d: Core reads CRC %r from %r'
                            % (crc, rs, got, reply))
        tail = reply.split(',')[-3:]
        if tail != [str(CAPACITY), str(crc), str(rs)]:
            problems.append('crc=%d resyncs=%d: last three fields %r, want '
                            'CapacityBytes,CrcOn,Resyncs = %r'
                            % (crc, rs, tail, [str(CAPACITY), str(crc), str(rs)]))
    return problems


CAP_ARG = '(unsigned long long)capBytes'
CRC_ARG = 'crcOn ? 1u : 0u'
RS_ARG = '(unsigned long)resyncs'


def mutants(call):
    """(name, mutated call). Each must be rejected by judge()."""
    out = []
    fmt_new, fmt_old = '%u-%02u,%llu,%u,%lu', '%u-%02u,%u,%lu,%llu'
    order_new = '%s,\n' % CAP_ARG
    if call.count(fmt_new) != 1 or call.count(CAP_ARG) != 1:
        raise Refused('mutant anchors not found exactly once in the call; '
                      'update the mutants with the format')
    # 1. #1359's order: capacity appended last.
    m = call.replace(fmt_new, fmt_old)
    m = m.replace(CAP_ARG + ',', '', 1).replace(RS_ARG + ')', RS_ARG + ',\n' + CAP_ARG + ')')
    out.append(('capacity appended last (#1359 order)', m))
    # 2. CRC flag and resync count swapped.
    m = call.replace(CRC_ARG + ', ' + RS_ARG, RS_ARG + ', ' + CRC_ARG)
    m = m.replace('%llu,%u,%lu', '%llu,%lu,%u')
    out.append(('CrcOn and Resyncs swapped', m))
    # 3. capacity no longer reported.
    m = call.replace(fmt_new, '%u-%02u,%u,%lu').replace(order_new, '', 1)
    m = m.replace(CAP_ARG + ',', '', 1)
    out.append(('capacity dropped', m))
    for name, mc in out:
        if mc == call:
            raise Refused('mutant %r changed nothing' % name)
    return out


def main(argv):
    call = snprintf_call(read(SRC))
    with tempfile.TemporaryDirectory(prefix='c1419_') as wd:
        problems = judge(build(call, wd, 'base'))
        for p in problems:
            print('FINDING: %s' % p)
        if problems:
            return 1
        if '--self-test' in argv:
            survived = []
            for name, mc in mutants(call):
                killed = bool(judge(build(mc, wd, 'm')))
                print('  mutant %-40s -> %s' % (name, 'killed' if killed else 'SURVIVED'))
                if not killed:
                    survived.append(name)
            if survived:
                print('SURVIVING MUTANTS: %s' % survived)
                return 1
    print('OK: SD:INFO? ends CapacityBytes,CrcOn,Resyncs; Core reads the CRC '
          'flag correctly in %d cases' % len(CASES))
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv))
    except (Refused, hf.UnaccountedOccurrence) as exc:
        sys.stderr.write('REFUSED: %s\n' % exc)
        sys.exit(2)
