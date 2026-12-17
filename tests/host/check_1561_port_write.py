#!/usr/bin/env python3
"""#1561: GPIO_PortWrite() (plib_gpio.c) touches only the pins in its mask.

Cuts the real function out of the generated file, compiles it into
test_1561_port_write.c and runs it. Then runs the same test on mutants, the
first being the code the generator emits, and requires each of them to fail.
A regeneration that drops the patch therefore turns this red.

Usage: check_1561_port_write.py [plib_gpio.c]
"""
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PLIB = os.path.join(HERE, '../../firmware/src/config/default/peripheral/gpio/plib_gpio.c')
HEAD = 'void GPIO_PortWrite(GPIO_PORT port, uint32_t mask, uint32_t value)\n{\n'
REG = '*(volatile uint32_t *)(&%s + (port * 0x40U))'
SET = REG % 'LATASET' + ' = mask & value;'
CLR = REG % 'LATACLR' + ' = mask & ~value;'

MUTANTS = [
    ('generated whole-port write', lambda b: HEAD + '    %s = (%s & (~mask)) | (mask & value);\n}\n'
     % (REG % 'LATA', REG % 'LATA')),
    ('no SET', lambda b: b.replace(SET, '')),
    ('no CLR', lambda b: b.replace(CLR, '')),
    ('SET ignores the mask', lambda b: b.replace('= mask & value;', '= value;')),
    ('CLR ignores the mask', lambda b: b.replace('= mask & ~value;', '= ~value;')),
    ('SET and CLR swapped', lambda b: b.replace('LATASET', 'X').replace('LATACLR', 'LATASET').replace('X', 'LATACLR')),
    ('wrong port stride', lambda b: b.replace('0x40U', '0x10U')),
]


def passes(body):
    with tempfile.TemporaryDirectory() as tmp:
        uut = os.path.join(tmp, 'uut.h')
        with open(uut, 'w') as f:
            f.write(body)
        exe = os.path.join(tmp, 't')
        cc = subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', HERE,
                             '-DUUT_1561="%s"' % uut, '-o', exe, os.path.join(HERE, 'test_1561_port_write.c')],
                            capture_output=True, text=True)
        if cc.returncode != 0:
            sys.exit('#1561: does not compile:\n' + cc.stderr + body)
        run = subprocess.run([exe], capture_output=True, text=True)
        return run.returncode == 0, run.stdout


def main():
    with open(sys.argv[1] if len(sys.argv) > 1 else PLIB, encoding='utf-8') as f:
        found = re.findall(re.escape(HEAD) + r'.*?^\}\n', f.read(), flags=re.S | re.M)
    if len(found) != 1:
        sys.exit('#1561: found %d definitions of GPIO_PortWrite in plib_gpio.c, expected 1' % len(found))
    ok, out = passes(found[0])
    if not ok:
        sys.exit('\n'.join(out.splitlines()[:4]) + '\n#1561: GPIO_PortWrite changes pins outside its mask. If plib_gpio.c was regenerated, '
                 're-apply the patch (docs/BUILD_AND_TOOLCHAIN.md).')
    for name, mutate in MUTANTS:
        body = mutate(found[0])
        if body == found[0]:
            sys.exit('#1561: mutant "%s" changed nothing' % name)
        if passes(body)[0]:
            sys.exit('#1561: mutant "%s" passed the test' % name)
    print('#1561 GPIO_PortWrite: only the masked pins; %d mutants caught' % len(MUTANTS))


if __name__ == '__main__':
    main()
