#!/usr/bin/env python3
"""Cut the PWM setters out of DIO.h, DIO.c and SCPIDIO.c for
test_1544_pwm_duty.c. Exits 1 if one of them is not there exactly once."""
import re
import sys

dio_h, dio_c, scpi_c = (open(p, encoding='utf-8').read().replace('\r\n', '\n')
                        for p in sys.argv[1:4])
out = []


def cut(text, pattern, end):
    hits = list(re.finditer(pattern, text, re.M))
    if len(hits) != 1:
        sys.exit('gen_1544_pwm: %d matches for %s' % (len(hits), pattern))
    start = hits[0].start()
    out.append(text[start:text.index(end, start) + len(end)])


cut(dio_h, r'^typedef enum \{\n    DIO_PWM_OK', '} DioPwmResult_t;\n')
cut(dio_c, r'^uint32_t DIO_PwmMinFrequencyHz\(void\) \{', '\n}\n')
cut(dio_c, r'^DioPwmResult_t DIO_PWMDutyCycleSet\(.*\{', '\n}\n')
cut(dio_c, r'^DioPwmResult_t DIO_PWMFrequencySet\(.*\{', '\n}\n')
cut(scpi_c, r'^scpi_result_t SCPI_PWMChannelFrequencySet\(.*\{', '\n}\n')
cut(scpi_c, r'^scpi_result_t SCPI_PWMChannelDUTYSet\(.*\{', '\n}\n')
print('\n'.join(out))
