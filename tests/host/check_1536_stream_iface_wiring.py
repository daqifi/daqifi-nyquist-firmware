#!/usr/bin/env python3
"""#1536 / #1529 wiring pins for START's interface choice in SCPIInterface.c.

test_1536_stream_iface_choice.c proves the decisions in StreamIfaceChoice.h; it
cannot see whether SCPIInterface.c (not host-buildable) uses them. This reads
the real source, comments stripped:

  P1  START resolves its interface with StreamIface_ForStart on the stored
      value, gStreamIfaceAdopted and the live test, in one critical section;
  P2  START's publish stores the choice and then the memory, in one critical
      section, and only if no SYST:STR:INT landed since the detect;
  P3  a refused START that puts the old value back puts the memory back, in
      the same critical section;
  P4  SYST:STR:INT clears the memory for every accepted value, in the critical
      section that stores it;
  P5  nothing else writes gStreamIfaceAdopted;
  P6  CONF:CAP:JSON? resolves through the same rule as START;
  P7  #1529: START refuses WiFi with SD enabled, whatever the SD mode, with
      -221 and an error return, before it stops the previous session, changes
      the SD manager or publishes the interface.

--self-test first requires the real source to pass, then requires every mutated
copy to fail on the pin it aims at.
"""
import re
import sys
from pathlib import Path

SRC = (Path(__file__).resolve().parents[2]
       / 'firmware/src/services/SCPI/SCPIInterface.c')
LIVE = (r'{0}\s*->\s*IsEnabled\s*\|\|\s*{0}\s*->\s*Running')


def strip_comments(text):
    text = text.replace('\r\n', '\n')
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', '', text)


def body(text, signature):
    """The brace-matched body of the definition (not a prototype)."""
    for m in re.finditer(re.escape(signature), text):
        close = re.compile(r'\)\s*([{;])').search(text, m.end())
        if not close or close.group(1) == ';':
            continue
        depth, start = 0, close.end() - 1
        for k in range(start, len(text)):
            depth += {'{': 1, '}': -1}.get(text[k], 0)
            if depth == 0:
                return text[start:k + 1]
    return ''


def sections(src):
    return re.findall(r'taskENTER_CRITICAL\(\);(.*?)taskEXIT_CRITICAL\(\);',
                      src, re.S)


def problems(raw):
    text = strip_comments(raw)
    out = []
    start = body(text, 'SCPI_StartStreamingClaimed(')
    undo = body(text, 'SCPI_UnpublishStartInterface(')
    setter = body(text, 'SCPI_SetStreamInterface(')
    resolve = body(text, 'SCPI_ResolveStartInterface(')
    capjson = body(text, 'SCPI_CapabilitiesJsonGet(')
    for name, b in (('START', start), ('unpublish', undo), ('setter', setter),
                    ('resolver', resolve), ('CAP:JSON', capjson)):
        if not b:
            return ['P0: %s not found' % name]

    detect = (r'ifaceAtDetect\s*=\s*pRunTimeStreamConfig->ActiveInterface;\s*'
              r'ifaceForStart\s*=\s*StreamIface_ForStart\(\s*ifaceAtDetect,\s*'
              r'gStreamIfaceAdopted,\s*' + LIVE.format('pRunTimeStreamConfig')
              + r',\s*detectedInterface\s*\);')
    if not any(re.search(detect, s) for s in sections(start)) \
            or len(re.findall(r'\bifaceForStart\s*=[^=]', start)) > 2:
        out.append('P1: START does not resolve through StreamIface_ForStart')

    publish = (r'pRunTimeStreamConfig->ActiveInterface\s*=\s*ifaceForStart;\s*'
               r'if\s*\(\s*gStreamIfaceSetCount\s*==\s*ifaceSetsPinned\s*\)\s*'
               r'\{\s*gStreamIfaceAdopted\s*=\s*StreamIface_AdoptedAfterStart\('
               r'\s*ifaceAtPublish,\s*gStreamIfaceAdopted,\s*ifaceForStart\s*'
               r'\);\s*\}')
    if not any(re.search(publish, s) for s in sections(start)):
        out.append('P2: START does not publish the choice with its memory')

    restore = (r'cfg->ActiveInterface\s*=\s*original;\s*gStreamIfaceAdopted\s*='
               r'\s*StreamIface_AdoptedAfterRestore\(\s*original\s*\);')
    if not any(re.search(restore, s) for s in sections(undo)):
        out.append('P3: a refused START does not restore the memory')

    clear = (r'gStreamIfaceSetCount\+\+;\s*gStreamIfaceLastSet\s*=\s*newIface;'
             r'\s*gStreamIfaceAdopted\s*=\s*false;')
    if not any(re.search(clear, s) for s in sections(setter)):
        out.append('P4: SYST:STR:INT does not clear the memory')

    # The definition and the three writes above.
    if len(re.findall(r'\bgStreamIfaceAdopted\s*=[^=]', text)) != 4:
        out.append('P5: gStreamIfaceAdopted has another writer')

    rule = (r'active\s*=\s*cfg->ActiveInterface;\s*chosen\s*=\s*'
            r'StreamIface_ForStart\(\s*active,\s*gStreamIfaceAdopted,\s*'
            + LIVE.format('cfg') + r',\s*caller\s*\);')
    if not any(re.search(rule, s) for s in sections(resolve)) \
            or not re.search(r'effIf\s*=\s*SCPI_ResolveStartInterface\('
                             r'\s*context,\s*scq,\s*NULL\s*\);', capjson):
        out.append('P6: CAP:JSON does not use START\'s rule')

    refuse = re.search(
        r'if\s*\(\s*ifaceForStart\s*==\s*StreamingInterface_WiFi\s*&&\s*'
        r'pSDCardSettings\s*!=\s*NULL\s*&&\s*pSDCardSettings->enable\s*\)\s*'
        r'\{\s*LOG_E\([^;]*;\s*SCPI_ErrorPush\(\s*context,\s*'
        r'SCPI_ERROR_SETTINGS_CONFLICT\s*\);\s*return SCPI_RES_ERR;\s*\}',
        start)
    effects = [m.start() for m in re.finditer(
        r'pRunTimeStreamConfig->(?:IsEnabled|ActiveInterface)\s*=[^=]|'
        r'pSDCardSettings->\w+\s*=[^=]|sd_card_manager_UpdateSettings|'
        r'PrepareStreamingBuffers\(', start)]
    if not refuse:
        out.append('P7: START over WiFi is not refused for SD enabled')
    elif not effects or refuse.start() > min(effects):
        out.append('P7: the refusal comes after START changed something')
    return out


MUTANTS = [
    ('P1', 'ifaceForStart = StreamIface_ForStart(ifaceAtDetect, gStreamIfaceAdopted,',
     'ifaceForStart = StreamIface_ForStart(ifaceAtDetect, false,'),
    ('P2', 'if (gStreamIfaceSetCount == ifaceSetsPinned) {\n            gStreamIfaceAdopted',
     'if (true) {\n            gStreamIfaceAdopted'),
    ('P2', 'ifaceAtPublish, gStreamIfaceAdopted, ifaceForStart);',
     'ifaceForStart, gStreamIfaceAdopted, ifaceForStart);'),
    ('P3', 'gStreamIfaceAdopted = StreamIface_AdoptedAfterRestore(original);', ''),
    ('P4', 'gStreamIfaceAdopted = false;    /*', '/*'),
    ('P5', 'static void SCPI_UnpublishStartInterface(',
     'static void Extra(void) { gStreamIfaceAdopted = true; }\n'
     'static void SCPI_UnpublishStartInterface('),
    ('P6', 'SCPI_ResolveStartInterface(context, scq, NULL);',
     'scq->ActiveInterface;'),
    ('P6', 'chosen = StreamIface_ForStart(active, gStreamIfaceAdopted,',
     'chosen = StreamIface_ForStart(active, false,'),
    ('P7', 'pSDCardSettings != NULL && pSDCardSettings->enable) {\n        /* Both',
     'pSDCardSettings != NULL && pSDCardSettings->enable &&\n'
     '        pSDCardSettings->mode == SD_CARD_MANAGER_MODE_WRITE) {\n        /* Both'),
    ('P7', '"stream, or STR:INT 2 to record to SD (#1529)");\n'
           '        SCPI_ErrorPush(context, SCPI_ERROR_SETTINGS_CONFLICT);',
     '"stream, or STR:INT 2 to record to SD (#1529)");'),
    ('P7', '    /* #1529: SD and WiFi share one SPI bus',
     '    pRunTimeStreamConfig->IsEnabled = false;\n'
     '    /* #1529: SD and WiFi share one SPI bus'),
]


def main():
    raw = SRC.read_text(encoding='utf-8').replace('\r\n', '\n')
    found = problems(raw)
    if '--self-test' not in sys.argv[1:]:
        for p in found:
            print('FAIL #1536/#1529: ' + p)
        if not found:
            print('OK #1536/#1529: interface memory and WiFi+SD refusal wired')
        return 1 if found else 0

    if found:
        print('self-test control FAILED: %s' % found)
        return 1
    bad = 0
    for pin, old, new in MUTANTS:
        if raw.count(old) != 1:
            print('self-test: mutant target for %s found %d times: %r'
                  % (pin, raw.count(old), old[:60]))
            bad += 1
            continue
        got = problems(raw.replace(old, new))
        if not any(p.startswith(pin + ':') for p in got):
            print('self-test: %s mutant NOT caught: %r' % (pin, old[:60]))
            bad += 1
    print('self-test: %d mutants, %d missed' % (len(MUTANTS), bad))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
