#!/usr/bin/env python3
"""#1547: test_1547_pwm_off.c must fail on each mutant of the PWM-off branch
of DIO_PWMWriteStateSingle, and pass on the unmutated file (the control).

  main     -- the branch as it was before #1547: buffer off, nothing else
  no-drive -- the latch is written but the pin is not given back to DIO
  late     -- the latch is written after the compare unit lets go
  latch-in -- an input gets its latch written first too, not its buffer off
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
DIO = os.path.join(HERE, '../../firmware/src/HAL/DIO.c')
SCPI = os.path.join(HERE, '../../firmware/src/services/SCPI/SCPIDIO.c')
CC = os.environ.get('CC', 'gcc')

src = open(DIO, encoding='utf-8').read().replace('\r\n', '\n')
m = re.search(r'    \} else \{\n        /\* #1547:.*?\n    \}\n    return true;\n\}',
              src, re.S)
if not m:
    sys.exit('check_1547: the PWM-off branch was not found')
branch = m.group(0)
first = re.search(r'        if \(gpRuntimeBoardConfig->DIOChannels\.Data\[ dataIndex \]\.IsInput\) \{\n'
                  r'.*?\n        \}\n', branch, re.S).group(0)
latch = re.search(r'            WriteGpioPin\(gpBoardConfig->DIOChannels\.Data\[ dataIndex \]'
                  r'\.DataChannel,.*?\);\n', first, re.S).group(0)
unmap = '        OcmpApi_Disable(pwmModId, pwmPPSPinNo);\n'
drive = '        (void)DIO_WriteStateSingle(dataIndex);\n'
for part in (first, unmap, drive):
    if branch.count(part) != 1:
        sys.exit('check_1547: a statement of the branch moved: %r' % part[:60])

MUTANTS = {
    'control': branch,
    'main': '    } else {\n' + unmap +
            '        WriteGpioPin(enableChannel, enableBitPos, enableInverted);\n'
            '    }\n    return true;\n}',
    'no-drive': branch.replace(drive, ''),
    'late': branch.replace(first, '').replace(unmap, unmap + first),
    'latch-in': branch.replace(first, latch.replace('            ', '        ', 1)),
}


def run(name, body):
    with tempfile.TemporaryDirectory() as d:
        dio = os.path.join(d, 'DIO.c')
        open(dio, 'w', encoding='utf-8').write(src.replace(branch, body))
        gen = subprocess.run([sys.executable, os.path.join(HERE, 'gen_1547_pwm_off.py'),
                              dio, SCPI], capture_output=True, text=True)
        if gen.returncode:
            sys.exit('check_1547: %s: the cut failed: %s' % (name, gen.stderr))
        open(os.path.join(d, 'gen_1547_pwm_off.h'), 'w').write(gen.stdout)
        # The test is compiled from the temporary directory: a quoted #include
        # looks next to the including file first, which in tests/host is the
        # unmutated gen_1547_pwm_off.h.
        test = os.path.join(d, 'test_1547_pwm_off.c')
        open(test, 'w').write(open(os.path.join(HERE, 'test_1547_pwm_off.c')).read())
        exe = os.path.join(d, 'run')
        subprocess.run([CC, '-std=c11', '-Wall', '-Wextra', '-I', d, '-o', exe, test],
                       check=True)
        return subprocess.run([exe], capture_output=True).returncode


bad = 0
for name, body in MUTANTS.items():
    rc = run(name, body)
    ok = rc == 0 if name == 'control' else rc != 0
    print('#1547 %-8s %s' % (name, ('passes' if rc == 0 else 'fails') +
                              ('' if ok else '  <-- WRONG')))
    bad += not ok
sys.exit(1 if bad else 0)
