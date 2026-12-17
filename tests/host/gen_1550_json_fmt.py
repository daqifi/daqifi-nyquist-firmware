#!/usr/bin/env python3
"""Cut the number writers out of JSON_Encoder.c for test_1550_json_fmt.c.
Exits 1 if one of them is not there exactly once, or if Json_Encode does not
call it exactly once."""
import re
import sys

src = open(sys.argv[1], encoding='utf-8').read().replace('\r\n', '\n')
encode = src[src.index('\nsize_t Json_Encode('):]
for name, called in (('json_PutText', False), ('json_PutUint', False),
                     ('json_PutEnd', False), ('json_WriteAinHead', True),
                     ('json_WriteVolts', True)):
    hits = list(re.finditer(r'^static [^\n;]*\b%s\([^;{]*\{' % name, src, re.M))
    if len(hits) != 1:
        sys.exit('gen_1550: %d definitions of %s' % (len(hits), name))
    if called and len(re.findall(r'\b%s\(' % name, encode)) != 1:
        sys.exit('gen_1550: Json_Encode does not call %s exactly once' % name)
    start = hits[0].start()
    print(src[start:src.index('\n}\n', start) + 3])
