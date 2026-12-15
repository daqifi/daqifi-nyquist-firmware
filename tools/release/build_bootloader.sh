#!/usr/bin/env bash
#
# build_bootloader.sh -- build the USB bootloader ALONE, from a commit.
#
# The obvious build needs the application: usb_bootloader.X names daqifi.X as a
# loadable, so its makefile builds the application first, then merges both into
# usb_bootloader.X.production.unified.hex. The bootloader's own hex is complete
# before that merge. This script drops those steps from the generated makefile.
#
# It builds in a temporary copy of the commit, so uncommitted edits are NOT
# built, and the tracked hex under usb_bootloader.X/dist/ is not touched.
#
# Usage:
#   bash tools/release/build_bootloader.sh [--ref COMMIT] [--out DIR]
#
#   --ref COMMIT   what to build (default HEAD)
#   --out DIR      where the .hex, .elf and .map go (default bootloader/out)
#
# Check of the recipe: --ref 0456e06d, the commit that last changed the tracked
# hex, gives sha256 8b50b49c7e23aebcd443c542c6d39bbcbb87c471c43aa16c0d68eb7fa893a99f,
# the same as that hex (#1391).
#
# It programs nothing. Requires MPLAB X v6.30, XC32 v2.50 and WSL.
#
set -euo pipefail

MPLABX="/mnt/c/Program Files/Microchip/MPLABX/v6.30"
MAKE="$MPLABX/gnuBins/GnuWin32/bin/make.exe"
PRJGEN_WIN='C:\Program Files\Microchip\MPLABX\v6.30\mplab_platform\bin\prjMakefilesGenerator.bat'
XC32="/mnt/c/Program Files/Microchip/xc32/v2.50/bin/xc32-gcc.exe"
XC32_WIN='C:\Program Files\Microchip\xc32\v2.50\bin\xc32-gcc.exe'
CONF=usbdevice_pic32mz_ef_sk
APP_HEX='../../../firmware/daqifi.X/dist/default/production/daqifi.X.production.hex'

die() { printf 'FATAL: %s\n' "$*" >&2; exit 1; }

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
REF=HEAD
OUT="$REPO/bootloader/out"
while [ $# -gt 0 ]; do
  case "$1" in
    --ref) [ $# -ge 2 ] || die "--ref needs a commit"; REF="$2"; shift 2 ;;
    --out) [ $# -ge 2 ] || die "--out needs a directory"; OUT="$2"; shift 2 ;;
    *) die "unknown argument: $1" ;;
  esac
done

[ -x "$MAKE" ] || die "MPLAB X v6.30 make not found: $MAKE"
[ -x "$XC32" ] || die "XC32 v2.50 not found: $XC32 (v4.60 does not compile this project, #65)"
CC_SAYS="$("$XC32" --version 2>/dev/null | head -1 | tr -d '\r')"
case "$CC_SAYS" in
  *"Compiler v2.50 "*) ;;
  *) die "only XC32 v2.50 builds this project, but $XC32 says: $CC_SAYS" ;;
esac
SHA="$(git -C "$REPO" rev-parse --verify --quiet "$REF^{commit}")" || die "no such commit: $REF"
[ -z "$(git -C "$REPO" status --porcelain -- bootloader)" ] ||
  echo "NOTE: bootloader/ has uncommitted changes; they are not in this build."
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"               # the script changes directory below

# On the Windows drive, because the tools are Windows programs, and short,
# because the project's own paths are long.
WINTMP="$(wslpath "$(powershell.exe -NoProfile -Command '[IO.Path]::GetTempPath()' | tr -d '\r')")"
WORK="$(mktemp -d "$WINTMP/btl.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
git -C "$REPO" archive "$SHA" bootloader/firmware | tar -x -C "$WORK"
PRJ="$WORK/bootloader/firmware/usb_bootloader.X"
BUILT="$PRJ/dist/$CONF/production/usb_bootloader.X.production"
rm -rf "$PRJ/dist" "$PRJ/build"         # the commit carries the tracked hex
cd "$PRJ"

echo "Building the bootloader from $SHA"
# PowerShell starts in this directory; its path is never put in the command.
powershell.exe -NoProfile -Command "& '$PRJGEN_WIN' -v ." >"$WORK/gen.log" 2>&1 || true
MK="nbproject/Makefile-$CONF.mk"
[ -f "$MK" ] || { tail -20 "$WORK/gen.log" >&2; die "makefile generation failed"; }
TOOLS="nbproject/Makefile-local-$CONF.mk"
grep -qF "MP_CC=\"$XC32_WIN\"" "$TOOLS" || die "the generated makefile does not use XC32 v2.50"
OTHER="$(grep -iE '^MP_.*xc32' "$TOOLS" | grep -vF '\xc32\v2.50\' || true)"
[ -z "$OTHER" ] || die "the generated makefile also uses another compiler: $OTHER"

# The production rule's prerequisite, and the merge after the hex is written.
python3 - "$MK" "$APP_HEX" <<'PY' || die "the generated makefile is not the shape this script knows"
import sys
path, app = sys.argv[1:]
text = open(path, newline="").read()
lines = text.splitlines(keepends=True)
out, prereq, merge = [], 0, 0
for line in lines:
    body = line.rstrip("\r\n")
    if not body.startswith("\t") and body.endswith(" " + app):
        line = body[:-len(app) - 1] + line[len(body):]
        prereq += 1
    elif body.startswith("\t") and ("bin/hexmate" in body or "Creating unified hex" in body):
        merge += 1
        continue
    out.append(line)
text = "".join(out)
if (prereq, merge) != (1, 2) or app in text:
    sys.exit("expected 1 prerequisite and 2 merge lines, found %d and %d" % (prereq, merge))
open(path, "w", newline="").write(text)
PY

"$MAKE" -f "$MK" CONF="$CONF" SUB=no build >"$WORK/make.log" 2>&1 ||
  { grep -E 'error:|undefined reference|No rule' "$WORK/make.log" | head >&2 || true
    cp "$WORK/make.log" "$OUT/"; die "build failed; see $OUT/make.log"; }

# Bootloader only: every byte in boot flash, with the reset vector and the
# configuration words.
python3 - "$BUILT.hex" <<'PY' || die "the built hex is not a bootloader-only image"
import sys
base, at = 0, set()
for n, line in enumerate(open(sys.argv[1]), 1):
    rec = bytes.fromhex(line.strip()[1:])
    if sum(rec) & 0xFF:
        sys.exit("line %d: bad checksum" % n)
    size, addr, kind, data = rec[0], rec[1] << 8 | rec[2], rec[3], rec[4:-1]
    if kind == 4:
        base = int.from_bytes(data, "big") << 16
    elif kind == 0:
        at.update(range(base + addr, base + addr + size))
    elif kind not in (1, 5):
        sys.exit("line %d: record type %d" % (n, kind))
outside = [a for a in at if not 0x1FC00000 <= a <= 0x1FC0FFFF]
if outside:
    sys.exit("%d byte(s) outside boot flash, first at 0x%08X" % (len(outside), min(outside)))
if not {0x1FC00000, 0x1FC0FFC0} <= at:
    sys.exit("no reset vector or no configuration words")
print("%d bytes, 0x%08X-0x%08X, boot flash only" % (len(at), min(at), max(at)))
PY

# The bootloader merged with an application must never leave here as a bootloader.
[ -z "$(find "$PRJ" -name '*unified*')" ] || die "the build made a unified file"

NAME="$OUT/usb_bootloader-${SHA:0:8}"
for ext in hex elf map; do cp "$BUILT.$ext" "$NAME.$ext"; done
echo "file     $NAME.hex"
echo "commit   $SHA"
echo "compiler XC32 v2.50"
echo "sha256   $(sha256sum < "$NAME.hex" | cut -d' ' -f1)"
