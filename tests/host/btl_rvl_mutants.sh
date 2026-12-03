#!/usr/bin/env bash
# Mutants for test_btl_reset_vector_last.c and test_1198's JMP_TO_APP flush
# and READ_CRC source.
#
# Each mutant is a COPY of the real nvm.c or datastream.c with one line
# disabled, put first on the include path, so the source tree is never
# modified. The matching test must FAIL against every mutant; a mutant it
# survives means the test no longer proves that line matters. Each edit must
# change exactly one line: zero means the pattern no longer matches the source
# (re-derive the mutant before trusting the test), more means it is ambiguous.
#
# Usage (from tests/host, as the Makefile runs it):
#   bash btl_rvl_mutants.sh CC BTL_SRC_DIR BTL_SYSCFG_DIR
set -u
CC=$1
SRC=$2
SYSCFG=$3
OUT=run_btl_rvl_mutant
NVM="$SRC/nvm.c"
DS="$SRC/datastream/datastream.c"
RVL_INC="-Istubs/btl_rvl -I$SYSCFG -I$SRC"
B1198_INC="-Istubs/btl_1198 -I$SYSCFG -I$SYSCFG/framework -I$SRC"
fail=0

mutate() {      # mutate <src> <dest> <sed-program>
    mkdir -p "$(dirname "$2")"
    sed "$3" "$1" > "$2"
    local n
    n=$(diff "$1" "$2" | grep -c '^<')
    if [ "$n" != "1" ]; then
        echo "ERROR: mutant edit changed $n lines of $1 (want exactly 1): $3"
        exit 1
    fi
}

expect_fail() { # expect_fail <name> <binary> <what it proves>
    if "./$2" > "$OUT/$1.log" 2>&1; then
        echo "ERROR: the test PASSED against mutant '$1'. It no longer proves $3."
        fail=1
    else
        echo "  mutant $1: killed"
    fi
}

rm -rf "$OUT"
mkdir -p "$OUT"

rvl_mutant() {  # rvl_mutant <name> <sed-program> <what it proves>
    local d="$OUT/$1"
    mutate "$NVM" "$d/nvm.c" "$2"
    "$CC" -std=c11 -w -O0 -g -I"$d" $RVL_INC -c test_btl_rvl_nvm_uut.c -o "$d/uut.o" || exit 1
    "$CC" -std=c11 -w -O0 -g -o "$d/t" test_btl_reset_vector_last.c "$d/uut.o" || exit 1
    expect_fail "$1" "$d/t" "$3"
}

rvl_mutant capture \
    's/if (DeferredResetQuad_Capture(ProgAddress, &HexRecordSt))/if (0 \&\& DeferredResetQuad_Capture(ProgAddress, \&HexRecordSt))/' \
    "that the reset quad-word is held back from the per-record write"
rvl_mutant eof_flush \
    's/if (APP_FlushDeferredResetVector() != HEX_REC_NORMAL)/if (0 \&\& APP_FlushDeferredResetVector() != HEX_REC_NORMAL)/' \
    "that END_OF_FILE programs the reset quad-word"
rvl_mutant erase_clear \
    '/^void APP_FlashErase/,/^}/s/DeferredResetQuad_Clear();/(void)0;/' \
    "that ERASE_FLASH discards an abandoned load's capture"
rvl_mutant sticky_failure \
    '/Failed until the read-back/{n;s/deferredResetState = RESET_QUAD_FAILED;/(void)0;/;}' \
    "that a failed flush keeps failing until ERASE_FLASH (no ACK for a re-sent EOF)"
rvl_mutant readback \
    's/if (!DeferredResetQuad_MatchesFlash())/if (0)/' \
    "that the programmed reset quad-word is read back"
rvl_mutant committed_kept \
    's/deferredResetState = RESET_QUAD_COMMITTED;/deferredResetState = RESET_QUAD_NONE;/' \
    "that a successful flush keeps its shadow, so a re-sent final frame is ACKed"
rvl_mutant committed_compare \
    's/if (DeferredResetQuad_MatchesFlash())/if (1)/' \
    "that a record changing a committed reset quad-word fails the next EOF"
rvl_mutant crc_capture_ignored \
    '/^uint16_t APP_ReadFlashCrc/,/^}/s/if (deferredResetState == RESET_QUAD_PENDING)/if (0)/' \
    "that READ_CRC reads a pending reset quad-word from the capture"
rvl_mutant crc_capture_after_flush \
    '/^uint16_t APP_ReadFlashCrc/,/^}/s/if (deferredResetState == RESET_QUAD_PENDING)/if (deferredResetState != RESET_QUAD_NONE)/' \
    "that READ_CRC reads flash once the quad-word is programmed or failed"
rvl_mutant crc_offset \
    's/(const uint8_t \*)deferredResetQuad + offset, n)/(const uint8_t *)deferredResetQuad, n)/' \
    "that a range starting inside the quad-word takes the bytes at its offset"
rvl_mutant crc_clamp \
    's/            if (n > length - before)/            if (0)/' \
    "that a range ending inside the quad-word takes only the bytes it covers"
rvl_mutant crc_tail \
    's/return APP_CalculateCrcFrom(crc, flash + before + n, length - before - n);/return crc;/' \
    "that a range running past the quad-word reads flash for the rest"

# datastream.c: JMP_TO_APP must flush. test_1198_datastream_uut.c includes
# "datastream/datastream.c", so the copy goes in a datastream/ subdirectory.
d="$OUT/jmp_flush"
mutate "$DS" "$d/datastream/datastream.c" 's/^\([[:space:]]*\)(void)APP_FlushDeferredResetVector();/\1(void)0;/'
"$CC" -std=c11 -w -O0 -g -I"$d" $B1198_INC -I"$SRC/datastream" -c test_1198_datastream_uut.c -o "$d/uut.o" || exit 1
"$CC" -std=c11 -w -O0 -g -o "$d/t" test_1198_bootloader_drop_rejected_frame.c "$d/uut.o" || exit 1
expect_fail jmp_flush "$d/t" "that JMP_TO_APP programs the reset quad-word"

d="$OUT/crc_source"
mutate "$DS" "$d/datastream/datastream.c" 's/^\([[:space:]]*\)crc = APP_ReadFlashCrc(Address, Length);/\1crc = APP_CalculateCrc((uint8_t *)KVA0_TO_KVA1(Address), Length);/'
"$CC" -std=c11 -w -O0 -g -I"$d" $B1198_INC -I"$SRC/datastream" -c test_1198_datastream_uut.c -o "$d/uut.o" || exit 1
"$CC" -std=c11 -w -O0 -g -o "$d/t" test_1198_bootloader_drop_rejected_frame.c "$d/uut.o" || exit 1
expect_fail crc_source "$d/t" "that READ_CRC takes its CRC from nvm.c, which reads a deferred quad-word from the capture"

exit $fail
