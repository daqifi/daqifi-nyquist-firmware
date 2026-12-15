#!/usr/bin/env python3
"""#1532: is the folder list wired into sd_card_manager.c the way the host test assumes?

The list's logic is tested against the real card driver (test_1532_name_folders.c).
What that test cannot see is the state machine around it: where the list is set,
where it is cleared, and that the search asks it before it touches the card.
"""
import re
import sys

src = open(sys.argv[1], newline='').read().replace('\r\n', '\n')
test = open(sys.argv[2], newline='').read().replace('\r\n', '\n')
code = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), src, flags=re.S)
code = re.sub(r'//[^\n]*', '', code)
bad = []


def need(ok, what):
    if not ok:
        bad.append(what)


def squash(s):
    return re.sub(r'\s+', ' ', s).strip()


def body(head):
    i = code.index(head)
    j = code.index('{', i)
    depth = 0
    for k in range(j, len(code)):
        depth += (code[k] == '{') - (code[k] == '}')
        if depth == 0:
            return code[j:k + 1]
    raise SystemExit('unbalanced: ' + head)


CLEAR = 'SdNameFolders_Clear(&gSDCardData.nameFolders);'
need(code.count(CLEAR) == 2, 'the list must be cleared at exactly two places')
i = code.index('const bool isSessionFirstOpen = (gSDCardData.fileCounter == 0);')
first = code.index('if (isSessionFirstOpen) {', i)
need(squash(code[first:first + 1500]).startswith('if (isSessionFirstOpen) { ' + CLEAR),
     'the first open must clear the list before anything else')
um = code.index('case SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK:')
need(squash(code[um:um + 1500]).startswith(
    'case SD_CARD_MANAGER_PROCESS_STATE_UNMOUNT_DISK: ' + CLEAR),
    'the unmount must clear the list before anything else')

# Set only by the name choice, after its scan succeeded and was not foreign.
choose = body('static SdWriteRefuseReason sd_ChooseSessionName(SdName_Mode mode)')
need(code.count('SdNameFolders_Set(') == 2 and choose.count('SdNameFolders_Set(') == 2,
     'the list must be set only in sd_ChooseSessionName, twice')
c = squash(choose)
need('&foreign, &folders) == SDDEFNAME_STAT_FAULT) {' in c, 'the scan must fill the list')
fault = c.find('== SDDEFNAME_STAT_FAULT) {')
need(0 <= fault < c.find('SdNameFolders_Set('), 'a failed scan must return before the list is set')
need('if (!foreign) { SdNameFolders_Set(&gSDCardData.nameFolders, '
     'gpSDCardSettings->directory, base, folders); }' in c, 'first Set: the scanned name')
need('if (committed) { SdNameFolders_Set(&gSDCardData.nameFolders, '
     'gpSDCardSettings->directory, chosen, folders); }' in c, 'second Set: the committed name')
scan = squash(body('static SdDefName_Stat sd_PartScan('))
need('if (d.nameHere) { SdNameFolders_Note(folders, (unsigned)b); }' in scan,
     'every folder with a name must be noted')

# The search: ask the list first, and skip only the folder.
loop = code.index('for (uint32_t probe = gSDCardData.curBucket;')
s = squash(code[loop:loop + 3000])
need(s.startswith(
    'for (uint32_t probe = gSDCardData.curBucket; probe <= SD_CARD_MANAGER_MAX_BUCKET; probe++) { '
    'if (!SdNameFolders_MustProbe(&gSDCardData.nameFolders, gpSDCardSettings->directory, '
    'gpSDCardSettings->file, gSDCardData.fileCounter, (unsigned)gSDCardData.curBucket, '
    '(unsigned)probe)) { continue; } if (!sd_BuildBucketPath('),
    'the search must ask the list before it builds a path')
need(code.count('SdNameFolders_MustProbe(') == 1, 'one search asks the list')

# The host test feeds a directory entry exactly as sd_PartScanDir does.
feed = squash(test.split('/* FEED-BEGIN', 1)[1].split('*/', 1)[1].split('/* FEED-END */')[0])
need(feed.replace('&q,', 'q,').replace('(&d,', '(d,')
     in squash(body('static __attribute__((noinline)) SdDefName_Stat sd_PartScanDir(')),
     'sd_PartScanDir no longer feeds entries the way the host test does')

for b in bad:
    print('ERROR #1532 wiring: ' + b)
if not bad:
    print('OK: #1532 folder list is wired as tested')
sys.exit(1 if bad else 0)
