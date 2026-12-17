#!/usr/bin/env python3
"""Cut the PWM on/off path out of DIO.c and SCPIDIO.c for
test_1547_pwm_off.c. Exits 1 if one of them is not there exactly once."""
import re
import sys

dio_c, scpi_c = (open(p, encoding='utf-8').read().replace('\r\n', '\n')
                 for p in sys.argv[1:3])
out = []


def cut(text, pattern, end):
    hits = list(re.finditer(pattern, text, re.M))
    if len(hits) != 1:
        sys.exit('gen_1547_pwm_off: %d matches for %s' % (len(hits), pattern))
    start = hits[0].start()
    out.append(text[start:text.index(end, start) + len(end)])


cut(dio_c, r'^bool DIO_WriteStateSingle\(uint8_t dataIndex\) \{', '\n}\n')
cut(dio_c, r'^bool DIO_PWMWriteStateSingle\(uint8_t dataIndex\) \{', '\n}\n')
cut(scpi_c, r'^static scpi_result_t SCPI_PWMSingleStateSet\(uint8_t id, bool value\)\n\{',
    '\n}\n')
print('\n'.join(out))
