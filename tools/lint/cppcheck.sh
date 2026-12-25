#!/bin/bash
# Reproducible cppcheck wrapper for the firmware tree.
# Used by audits #409 (uninit RAM) and #410 (volatile qualifier),
# and by CI to gate PRs against new findings.
#
# Excludes third-party trees that we don't own:
#   - firmware/src/third_party (FreeRTOS, zlib, Ryu, and wolfSSL's sources,
#     which are no longer built since #1672)
#   - firmware/src/libraries (scpi, microrl)
#   - firmware/src/config -- MOSTLY Harmony-generated, but it also holds
#     hand-edited sub-trees; those outside ANALYSED_CONFIG below are
#     known-unanalysed and are added one at a time (#1165 option B)
#
# Suppressions file: tools/lint/cppcheck-suppress.txt
# Include paths derived from firmware/daqifi.X/nbproject/Makefile-default.mk.
#
# Invocation (#1169 -- the DEFAULT checks, writing the baseline is opt-in):
#   bash tools/lint/cppcheck.sh                          CHECK: compare with the committed
#                                                        baseline (as CI does), exit 1 on any difference
#   bash tools/lint/cppcheck.sh --write-baseline         regenerate the committed baseline
#                                                        (refuses if any finding is not already in it)
#   bash tools/lint/cppcheck.sh --write-baseline --force regenerate even with new findings
#   bash tools/lint/cppcheck.sh <path>                   write findings to <path> (the CI form;
#                                                        <path> may not be the committed baseline)
#   bash tools/lint/cppcheck.sh --self-test              prove the gate analyses FreeRTOS-including
#                                                        files and fails on an #error (#1309 Phase 2)
#
# Every mode FAILS on a cppcheck `#error` (preprocessorErrorDirective) that is
# not waived file:line in tools/lint/cppcheck-preproc-allow.txt: cppcheck does
# not analyse a configuration that reaches one (tools/lint/cppcheck_preproc.py).

set -euo pipefail

cd "$(git rev-parse --show-toplevel)"

BASELINE="tools/lint/cppcheck-baseline.txt"
WRITE=0
FORCE=0
SELFTEST=0
OUT=""
for arg in "$@"; do
  case "$arg" in
    --write-baseline) WRITE=1 ;;
    --force) FORCE=1 ;;
    --self-test) SELFTEST=1 ;;
    -*)
      echo "::error::unknown option: $arg (see the header of $0)" >&2
      exit 2
      ;;
    *)
      if [ -n "$OUT" ]; then
        echo "::error::more than one output path given" >&2
        exit 2
      fi
      OUT="$arg"
      ;;
  esac
done
# Validate AFTER parsing, so no combination depends on argument order.
if [ "$WRITE" = 1 ] && [ -n "$OUT" ]; then
  echo "::error::--write-baseline and an output path are mutually exclusive" >&2
  exit 2
fi
if [ "$SELFTEST" = 1 ] && [ "$#" != 1 ]; then
  echo "::error::--self-test takes no other argument" >&2
  exit 2
fi
if [ "$FORCE" = 1 ] && [ "$WRITE" != 1 ]; then
  echo "::error::--force only applies to --write-baseline" >&2
  exit 2
fi
# The path form is unguarded by design (CI writes to a scratch file), so it
# must not reach the committed baseline: that would re-open #1169 under
# another spelling. Compare FILE IDENTITY (`-ef`: same device and inode), not
# spellings: on a case-insensitive checkout `tools/LINT/...` is the baseline
# under a different string, and so is a symlink or hard link. The realpath
# compare covers the case where the baseline file does not exist yet.
if [ -n "$OUT" ] && { [ "$OUT" -ef "$BASELINE" ] \
     || [ "$(realpath -m -- "$OUT")" = "$(realpath -m -- "$BASELINE")" ]; }; then
  echo "::error::an output path may not be the committed baseline; use --write-baseline" >&2
  exit 2
fi
if [ "$WRITE" = 1 ]; then
  MODE=write
elif [ -n "$OUT" ]; then
  MODE=path
else
  MODE=check
fi

# Capture cppcheck output to a temp file first, then sort into the final
# OUT path. Sorting (LC_ALL=C bytewise) eliminates baseline drift from
# filesystem-traversal-order differences across runners and OSes.
TMP_OUT="$(mktemp)"
SORTED_OUT="$(mktemp)"
trap 'rm -f "$TMP_OUT" "$SORTED_OUT"' EXIT

# Parallelism: cppcheck emits findings in non-deterministic order under
# `-j N`, but the LC_ALL=C sort below normalizes ordering — so parallel
# + sort produces exactly the same baseline as single-threaded + sort.
# Override with CPPCHECK_JOBS env var when bisecting an ordering oddity.
# Validate: cppcheck rejects non-positive / non-numeric values with a
# generic argument error; reject early with a clear message instead.
JOBS="${CPPCHECK_JOBS:-$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)}"
case "$JOBS" in
  ''|*[!0-9]*)
    echo "::error::CPPCHECK_JOBS must be a positive integer, got: '$JOBS'" >&2
    exit 2
    ;;
  0)
    echo "::error::CPPCHECK_JOBS must be > 0, got: '$JOBS'" >&2
    exit 2
    ;;
esac

# Flags shared by every pass.
COMMON=(
  -j "$JOBS"
  --quiet
  --template='{file}:{line}:{column}: {severity}: {message} [{id}]'
  --enable=warning,style,performance,portability
  --inconclusive
  --suppressions-list=tools/lint/cppcheck-suppress.txt
  --suppress=missingIncludeSystem
  --suppress=unusedFunction
  --suppress=unusedStructMember
  -I firmware/src
  -I firmware/src/config/default
  -I firmware/src/config/default/driver/winc/include
  -I firmware/src/config/default/driver/winc/include/dev
  -I firmware/src/config/default/peripheral/cache
  -I firmware/src/config/default/system/fs/fat_fs/file_system
  -I firmware/src/config/default/system/fs/fat_fs/hardware_access
  -I firmware/src/libraries/scpi/libscpi/inc
  -I firmware/src/third_party/rtos/FreeRTOS/Source/include
  -I firmware/src/third_party/rtos/FreeRTOS/Source/portable/MPLAB/PIC32MZ
  -DHAVE_CONFIG_H
  # Without this, every translation unit that includes FreeRTOS hits
  # portmacro.h:150's FPU #error and cppcheck drops that configuration, so
  # the file is NOT analysed (#1309: an injected out-of-bounds write in
  # streaming.c produced zero findings, because that #error was suppressed).
  # The XC32 build defines it for the PIC32MZ. Since #1309 Phase 2 a missing
  # define fails the gate rather than going silent (preproc_guard below).
  -D__mips_hard_float=1
)

# Hand-edited sub-trees of firmware/src/config that ARE analysed (#1165).
# driver/sdspi carries our shared-SPI4 lock / quarantine / detect-poll logic.
# Adding one is a deliberate act: regenerate the baseline and read the delta.
#
# They get their OWN pass only because they sit outside the main pass's
# `-i firmware/src/config` exclusion. Both passes carry
# -D__mips_hard_float=1 (see COMMON) so FreeRTOS-including files are analysed.
ANALYSED_CONFIG=(firmware/src/config/default/driver/sdspi)

# The #error guard (#1309 Phase 2). A cppcheck #error drops the file from
# analysis, and cppcheck can hide the report many ways: suppression ids take
# globs (`preprocessor*`, `*:file`), lists and --suppress take them, and
# --inline-suppr honours in-source comments. So the guard does not read any of
# that. It runs a SEPARATE pass whose flags are built from COMMON by an
# ALLOWLIST of preprocessor options only (detect_flags) -- no suppression of any
# spelling can reach it -- and fails on every #error that pass reports unless
# it is waived file:line, with a reason, in the allowlist.
PREPROC_ALLOW="tools/lint/cppcheck-preproc-allow.txt"
MAIN_TARGETS=(
  -i firmware/src/third_party
  -i firmware/src/libraries
  -i firmware/src/config
  firmware/src/
)

# detect_flags ARGS...: set DETECT to the preprocessor-relevant subset of ARGS
# (-I/-D/-U with their values, --std/--platform/--language/--include) plus a
# configuration-only check. Anything else in ARGS is dropped, by construction.
detect_flags() {
  DETECT=(--check-config --quiet -j "$JOBS"
    '--template={file}:{line}:{column}: {severity}: {message} [{id}]')
  local a take=0
  for a in "$@"; do
    if [ "$take" = 1 ]; then DETECT+=("$a"); take=0; continue; fi
    case "$a" in
      -I|-D|-U) DETECT+=("$a"); take=1 ;;
      -I?*|-D?*|-U?*|--std=*|--platform=*|--language=*|--include=*)
        DETECT+=("$a") ;;
    esac
  done
}

# detect OUT TARGETS...: the suppression-free #error pass over TARGETS.
detect() {
  local out="$1"; shift
  if ! LC_ALL=C LANG=C cppcheck "${DETECT[@]}" "$@" 2>>"$out" >/dev/null; then
    echo "::error::cppcheck (#error detection pass) exited non-zero:" >&2
    cat "$out" >&2
    return 1
  fi
}

# preproc_guard ALLOW DETECTED IN OUT: OUT = IN minus allowlisted #error lines;
# exit 1 on an unwaived #error in DETECTED or a stale allowlist entry.
preproc_guard() {
  python3 -I tools/lint/cppcheck_preproc.py --allow "$1" "$2" "$3" "$4"
}

if [ "$SELFTEST" = 1 ]; then
  # The guard's own logic first: pure, fast, no cppcheck.
  python3 -I tools/lint/cppcheck_preproc.py --self-test
  # Then the gate's REAL flags on a fixture that includes FreeRTOS through the
  # real port headers and plants a certain bug. With COMMON the bug must be
  # REPORTED (the file is analysed); without -D__mips_hard_float=1 the FPU
  # #error must fire, the bug must NOT be reported (the silent skip #1309 was
  # about), and the guard must fail -- even when the gate's flags ALSO carry
  # every suppression spelling that hides the #error from cppcheck itself.
  # The repository allowlist is NOT used here: the fixture cannot fire its
  # entries, which would read as stale. An empty one stands in.
  ST_DIR="$(mktemp -d)"
  trap 'rm -rf "$ST_DIR"' EXIT
  : >"$ST_DIR/allow.txt"
  cat >"$ST_DIR/selftest_freertos.c" <<'FIXTURE'
#include "FreeRTOS.h"
#include "task.h"
void cppcheck_selftest_oob(void)
{
    int a[2];
    a[5] = 0;
    (void)a;
}
FIXTURE
  FIX="$ST_DIR/selftest_freertos.c"
  # A file with its OWN #error, silenced in-source (the comment is honoured
  # only under --inline-suppr).
  cat >"$ST_DIR/selftest_own_error.c" <<'FIXTURE'
// cppcheck-suppress-file preprocessorErrorDirective
#ifndef CPPCHECK_SELFTEST_NEVER_DEFINED
#error this configuration is not analysed
#endif
FIXTURE
  OWN="$ST_DIR/selftest_own_error.c"
  NODEF=()
  for f in "${COMMON[@]}"; do
    [ "$f" = "-D__mips_hard_float=1" ] || NODEF+=("$f")
  done
  if [ "${#NODEF[@]}" = "${#COMMON[@]}" ]; then
    echo "::error::self-test: COMMON no longer carries -D__mips_hard_float=1" >&2
    exit 1
  fi
  # Spellings that hide the FPU #error from cppcheck (measured on cppcheck
  # 2.13.0 with -D set, as the gate runs it): id globs, and a `*` id scoped to
  # the header, which is the form the pre-#1309 suppression took.
  PORT=firmware/src/third_party/rtos/FreeRTOS/Source/portable/MPLAB/PIC32MZ/portmacro.h
  HIDE=(--suppress=preprocessor* --suppress=*Directive "--suppress=*:$PORT")
  ST_FAIL=0
  st_ck() {  # st_ck NAME RESULT(0 = pass)
    if [ "$2" = 0 ]; then echo "PASS $1"; else echo "FAIL $1"; ST_FAIL=1; fi
  }
  oob() { grep -q 'selftest_freertos.c:.*\[arrayIndexOutOfBounds\]' "$1"; }
  fpu() { grep -q 'portmacro.h:[0-9]*:[0-9]*: .*\[preprocessorErrorDirective\]' "$1"; }
  guard() {  # guard FILE FLAGS... ; gate + detection pass on FILE, returns guard exit
    local file="$1"; shift
    : >"$ST_DIR/g.txt"; : >"$ST_DIR/d.txt"
    LC_ALL=C LANG=C cppcheck "$@" "$file" 2>"$ST_DIR/g.txt" || true
    detect_flags "$@"
    detect "$ST_DIR/d.txt" "$file" || return 2
    local rc=0
    preproc_guard "$ST_DIR/allow.txt" "$ST_DIR/d.txt" "$ST_DIR/g.txt" \
      "$ST_DIR/o.txt" 2>/dev/null || rc=$?
    return "$rc"
  }

  RC=0; guard "$FIX" "${COMMON[@]}" || RC=$?
  oob "$ST_DIR/g.txt"
  st_ck "a FreeRTOS-including file is analysed with the gate's flags" $?
  fpu "$ST_DIR/d.txt" && R=1 || R=0
  st_ck "no #error fires with the gate's flags" $R
  st_ck "the guard passes the gate's flags (exit $RC)" "$RC"

  RC=0; guard "$FIX" "${NODEF[@]}" || RC=$?
  fpu "$ST_DIR/g.txt"
  st_ck "without the define the FPU #error fires" $?
  oob "$ST_DIR/g.txt" && R=1 || R=0
  st_ck "... and the file is silently NOT analysed (the #1309 hazard)" $R
  [ "$RC" = 1 ] && R=0 || R=1
  st_ck "... and the guard FAILS it (exit $RC)" $R

  for h in "${HIDE[@]}"; do
    RC=0; guard "$FIX" "${NODEF[@]}" "$h" || RC=$?
    fpu "$ST_DIR/g.txt" && R=1 || R=0
    st_ck "'$h' hides the FPU #error from the gate's own pass" $R
    [ "$RC" = 1 ] && R=0 || R=1
    st_ck "... and the guard still FAILS it (exit $RC)" $R
  done

  own() { grep -q 'selftest_own_error.c:[0-9]*:[0-9]*: .*\[preprocessorErrorDirective\]' "$1"; }
  RC=0; guard "$OWN" "${COMMON[@]}" || RC=$?
  own "$ST_DIR/d.txt"
  st_ck "a file's own #error is detected with the gate's flags" $?
  [ "$RC" = 1 ] && R=0 || R=1
  st_ck "... and fails the guard (exit $RC)" $R
  for h in --inline-suppr "--suppress=*:$OWN"; do
    RC=0; guard "$OWN" "${COMMON[@]}" "$h" || RC=$?
    own "$ST_DIR/g.txt" && R=1 || R=0
    st_ck "'${h/$ST_DIR\//}' hides that #error from the gate's own pass" $R
    [ "$RC" = 1 ] && R=0 || R=1
    st_ck "... and the guard still FAILS it (exit $RC)" $R
  done

  if [ "$ST_FAIL" = 0 ]; then
    echo "cppcheck.sh --self-test: PASS"
  else
    echo "cppcheck.sh --self-test: FAIL"
  fi
  exit "$ST_FAIL"
fi

# `if !` so set -e doesn't abort on cppcheck failure; we want to surface
# cppcheck's own error output (which goes to TMP_OUT via stderr) before
# exiting, otherwise CI just shows "step failed" with no diagnostic.
if ! LC_ALL=C LANG=C cppcheck "${COMMON[@]}" \
  "${MAIN_TARGETS[@]}" 2>"$TMP_OUT"; then
  echo "::error::cppcheck exited non-zero — captured output below:"
  cat "$TMP_OUT"
  exit 1
fi

TMP_CFG="$(mktemp)"
trap 'rm -f "$TMP_OUT" "$SORTED_OUT" "$TMP_CFG"' EXIT
if ! LC_ALL=C LANG=C cppcheck "${COMMON[@]}" \
  "${ANALYSED_CONFIG[@]}" 2>"$TMP_CFG"; then
  echo "::error::cppcheck (ANALYSED_CONFIG pass) exited non-zero — captured output below:"
  cat "$TMP_CFG"
  exit 1
fi
cat "$TMP_CFG" >>"$TMP_OUT"

TMP_GUARD="$(mktemp)"
TMP_DET="$(mktemp)"
trap 'rm -f "$TMP_OUT" "$SORTED_OUT" "$TMP_CFG" "$TMP_GUARD" "$TMP_DET"' EXIT
detect_flags "${COMMON[@]}"
detect "$TMP_DET" "${MAIN_TARGETS[@]}" || exit 1
detect "$TMP_DET" "${ANALYSED_CONFIG[@]}" || exit 1
if ! preproc_guard "$PREPROC_ALLOW" "$TMP_DET" "$TMP_OUT" "$TMP_GUARD"; then
  echo "::error::cppcheck reached an #error: a file was not analysed (see above)" >&2
  exit 1
fi

LC_ALL=C sort "$TMP_GUARD" >"$SORTED_OUT"

case "$MODE" in
  check)
    # The SAME comparator CI runs (line-insensitive multiset, #1309), so the
    # local check and the gate apply one rule. Exit 2 (cannot compare) stays 2.
    RC=0
    python3 -I tools/lint/cppcheck_compare.py "$BASELINE" "$SORTED_OUT" || RC=$?
    if [ "$RC" = 1 ]; then
      echo "::error::cppcheck findings differ from $BASELINE" >&2
      echo "Fix a real bug, or suppress a false positive in tools/lint/cppcheck-suppress.txt;" >&2
      echo "regenerate the baseline ONLY for resolved findings: $0 --write-baseline" >&2
    fi
    exit "$RC"
    ;;
  write)
    OUT="$BASELINE"
    # Refuse on any finding NOT already in the baseline, not on a count: a
    # change that fixes one finding and adds another keeps the count level
    # and would otherwise adopt the new one silently.
    # Line-insensitive, as the gate is: a finding that only moved is not new.
    # A baseline that does not exist yet accepts nothing.
    OLD="$BASELINE"; [ -e "$OLD" ] || OLD=/dev/null
    ADDED="$(python3 -I tools/lint/cppcheck_compare.py --count-added "$OLD" "$SORTED_OUT")"
    if [ "$ADDED" != 0 ] && [ "$FORCE" != 1 ]; then
      echo "::error::refusing to write the baseline: $ADDED finding(s) not in $BASELINE." >&2
      echo "Writing them would adopt new findings. Fix or suppress them; use --force only if deliberate." >&2
      python3 -I tools/lint/cppcheck_compare.py "$OLD" "$SORTED_OUT" >&2 || true
      exit 1
    fi
    ;;
esac

cp "$SORTED_OUT" "$OUT"

echo "Findings: $(wc -l < "$OUT") lines -> $OUT"
echo "By severity:"
# `|| true` so the script doesn't exit non-zero under `set -euo pipefail`
# when there are zero findings (grep returns 1 when nothing matches).
grep -oE '\[[[:alnum:]_]+\]' "$OUT" | sort | uniq -c | sort -rn | head -20 || true
