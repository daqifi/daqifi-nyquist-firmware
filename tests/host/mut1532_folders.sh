#!/usr/bin/env bash
# #1532: mutation proof for test_1532_name_folders.c and check_1532_wiring.py.
#
# Header mutants run the test against a mutated SdPartScan.h; source mutants run
# the wiring check against a mutated sd_card_manager.c. The unmutated control
# must PASS first. A mutant whose pattern does not match exactly once, that does
# not compile, or that dies by a signal is a harness error, never a kill.
#
# Usage: bash tests/host/mut1532_folders.sh   (exit 0 = all killed)
set -u
here="$(cd "$(dirname "$0")" && pwd)"
fw="$here/../../firmware/src"; util="$fw/Util"
ff="$fw/config/default/system/fs/fat_fs"; sdm="$fw/services/sd_card_services/sd_card_manager.c"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
cc="${CC:-cc}"; pass=0; fail=0
$cc -std=gnu11 -O1 -w -I"$here/stubs/ff_1532" -I"$ff/file_system" -I"$ff/hardware_access" -c -o "$work/ff.o" "$ff/file_system/ff.c" || exit 2
$cc -std=gnu11 -O1 -w -I"$here/stubs/ff_1532" -I"$ff/file_system" -c -o "$work/ffu.o" "$ff/file_system/ffunicode.c" || exit 2
swap() { python3 - "$@" <<'PY'
import sys
src, dst, old, new = sys.argv[1:5]
s = open(src, newline='').read().replace('\r\n', '\n')
if s.count(old) != 1:
    print('pattern matched %d times' % s.count(old)); sys.exit(2)
open(dst, 'w').write(s.replace(old, new))
PY
}
run_h() { $cc -std=gnu11 -O1 -w -I"$1" -I"$here/stubs/ff_1532" -I"$ff/file_system" -I"$ff/hardware_access" -I"$util" -I"$here" \
            -o "$1/t" "$here/test_1532_name_folders.c" "$work/ff.o" "$work/ffu.o" || return 99; "$1/t" >/dev/null 2>&1; }
run_s() { python3 "$here/check_1532_wiring.py" "$1" "$here/test_1532_name_folders.c" >/dev/null 2>&1; }
verdict() { case "$2" in
    1) echo "killed         $1"; pass=$((pass+1));;
    0) echo "SURVIVED       $1"; fail=$((fail+1));;
    *) echo "HARNESS ERROR  $1 (rc=$2)"; fail=$((fail+1));; esac; }
mh() { mkdir -p "$work/$1"; swap "$util/SdPartScan.h" "$work/$1/SdPartScan.h" "$2" "$3" || { verdict "$1" 98; return; }; run_h "$work/$1"; verdict "$1" $?; }
ms() { swap "$sdm" "$work/$1.c" "$2" "$3" || { verdict "$1" 98; return; }; run_s "$work/$1.c"; verdict "$1" $?; }
mkdir -p "$work/control"; cp "$util/SdPartScan.h" "$work/control/"
run_h "$work/control" && run_s "$sdm" || { echo "CONTROL FAILED"; exit 2; }
echo "control passes"

mh note_only_files '    if (kind != SDPARTSCAN_NONE) {
        d->nameHere = true;' '    if (kind != SDPARTSCAN_NONE && !isDirectory) {
        d->nameHere = true;'
mh note_only_data '    if (kind != SDPARTSCAN_NONE) {
        d->nameHere = true;' '    if (kind == SDPARTSCAN_PART_DATA) {
        d->nameHere = true;'
mh note_only_base_name '    if (kind != SDPARTSCAN_NONE) {
        d->nameHere = true;' '    if (kind != SDPARTSCAN_NONE && cand == 0u) {
        d->nameHere = true;'
mh note_everything '    if (kind != SDPARTSCAN_NONE) {
        d->nameHere = true;' '    if (true) {
        d->nameHere = true;'
mh note_last_folder_lost 'folder != 0u && folder <= SDNAMEFOLDERS_MAX' 'folder != 0u && folder < SDNAMEFOLDERS_MAX'
mh note_32_bits '*folders |= ((uint64_t)1u << (folder - 1u));' '*folders |= ((uint32_t)1u << ((folder - 1u) & 31u));'
mh plain_slash "|| strchr(name, '/') != NULL
            || SdManifest_PathHasNonAscii" "|| SdManifest_PathHasNonAscii"
mh plain_nonascii 'SdManifest_PathHasNonAscii(name) || SdManifest_PathHasAliasRisk(name)' 'SdManifest_PathHasAliasRisk(name)'
mh plain_tilde 'SdManifest_PathHasNonAscii(name) || SdManifest_PathHasAliasRisk(name)' 'SdManifest_PathHasNonAscii(name)'
mh plain_space "return last != ' ' && last != '.';" "return last != '.';"
mh plain_dot "return last != ' ' && last != '.';" "return last != ' ';"
mh set_keeps_old '                                     const char *name, uint64_t folders) {
    SdNameFolders_Clear(l);' '                                     const char *name, uint64_t folders) {'
mh set_long_dir 'strlen(dir) >= SDNAMEFOLDERS_TEXT || ' ''
mh set_long_name ' || strlen(name) >= SDNAMEFOLDERS_TEXT' ''
mh set_no_folders '    l->folders = folders;' '    l->folders = 0u;'
mh probe_ignores_valid 'if (!l->valid || part == 0u' 'if (part == 0u'
mh probe_first_open 'if (!l->valid || part == 0u || ' 'if (!l->valid || '
mh probe_current ' || folder == current
' '
'
mh probe_dir '            || strcmp(dir, l->dir) != 0 || strcmp(name, l->name) != 0) {' '            || strcmp(name, l->name) != 0) {'
mh probe_name '            || strcmp(dir, l->dir) != 0 || strcmp(name, l->name) != 0) {' '            || strcmp(dir, l->dir) != 0) {'
mh probe_bit 'return ((l->folders >> (folder - 1u)) & 1u) != 0u;' 'return ((l->folders >> (folder & 63u)) & 1u) != 0u;'

ms no_clear_at_first_open '                     * whichever path below runs. */
                    SdNameFolders_Clear(&gSDCardData.nameFolders);' '                     * whichever path below runs. */'
ms no_clear_at_unmount '             * and the card can be another one at the next mount. */
            SdNameFolders_Clear(&gSDCardData.nameFolders);' '             * and the card can be another one at the next mount. */'
ms set_when_foreign '    if (!foreign) {
        SdNameFolders_Set(' '    if (true) {
        SdNameFolders_Set('
ms set_uncommitted '        if (committed) {
            /* Same scan' '        if (true) {
            /* Same scan'
ms scan_not_noted '        if (d.nameHere) {' '        if (d.nameHere && false) {'
ms skip_ends_search '                                                     (unsigned)probe)) {
                            continue;' '                                                     (unsigned)probe)) {
                            break;'
ms altname_not_fed '            SdPartScan_DirFeed(d, q, st.altname, isDir);' '            (void)0;'
echo "killed $pass, not killed $fail"
[ "$fail" -eq 0 ]
