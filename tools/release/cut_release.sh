#!/usr/bin/env bash
#
# cut_release.sh — build + verify + package a BOOTLOADER-LINKED release hex.
#
# The release hex MUST be linked with old_hv2_bootld.ld (app @ 0x9D000480) so it
# does not clobber the bootloader on customer devices. The default MPLAB X
# "default" config is the STANDALONE bench layout (app @ 0x9D000000) — flashing
# that to a customer device bricks the bootloader. This script does the linker
# flip, regenerates the makefiles, clean-builds, HARD-VERIFIES the resulting hex
# shape, packages the .hex + .zip assets, and restores the working tree.
#
# It does NOT run `gh release create` (that step is irreversible and needs the
# release notes) — it prints the exact command to run.
#
# Scope of the checks: they stop mistakes (a dirty or flagged tree, stale or
# existing assets, the wrong commit or notes, a tag or release someone else
# created on GitHub) and refuse whenever they cannot get an answer. They do
# NOT defend against another process writing into this checkout WHILE the
# script or the publish chain runs: a file swapped between a check and its
# use cannot be caught from inside the same checkout. Run the cut and the
# publish from a checkout nothing else is using.
#
# Usage:
#   bash tools/release/cut_release.sh [--version X.Y.Z] [--keep-bootloader-makefiles]
#                                     [--prerelease-offered-to-customers]
#   bash tools/release/cut_release.sh --verify-publish <full SHA of the cut>
#
#   --version X.Y.Z   Expected FIRMWARE_REVISION (asserts version.h matches;
#                     does NOT edit version.h — bump + merge that via PR first).
#                     Defaults to whatever version.h currently holds.
#   --keep-bootloader-makefiles
#                     Skip the final regen-back-to-standalone (leaves the on-disk
#                     makefiles bootloader-linked). Default restores standalone so
#                     a subsequent bench `make` / flash isn't accidentally a
#                     ship-layout build. Either way DAQIFI_BUILD_KIND=1 is removed
#                     from the makefiles on exit (#1767), so a later build from
#                     them reports "development"; if it cannot be, the cut fails.
#   --prerelease-offered-to-customers
#                     Only for a pre-release that CUSTOMERS WILL BE OFFERED. By
#                     default the printed pre-release command (b) attaches the
#                     .zip only, and no .hex, so the in-app updater never offers
#                     it (#1742). With this option, (b) attaches the .hex too,
#                     and the in-app updater offers that firmware to every
#                     customer while it is the highest version. Refused with
#                     --verify-publish.
#   --verify-publish SHA
#                     Build nothing. Run IMMEDIATELY before publishing, from the
#                     checkout the cut was made in. Writes main's copy of the
#                     notes to .cut_release-notes-v<VER>.md and checks that its four header
#                     lines are present once each, that its Release commit is SHA
#                     and its Published hex sha256 is the hex's, that the .zip
#                     holds exactly that .hex, and that neither a v<VER> release
#                     nor a v<VER> tag on another commit exists. Prints OK or
#                     stops with FATAL.
#
# Run from the repo root. Requires: MPLAB X v6.30, XC32 v4.60, WSL (wslpath),
# powershell.exe (for the Windows-side makefile regen — the Linux-side
# prjMakefilesGenerator fails with "Device pack missing" on this toolchain).
#
set -euo pipefail

MPLABX="/mnt/c/Program Files/Microchip/MPLABX/v6.30"
MAKE="$MPLABX/gnuBins/GnuWin32/bin/make.exe"
PRJGEN_WIN='C:\Program Files\Microchip\MPLABX\v6.30\mplab_platform\bin\prjMakefilesGenerator.bat'

KEEP_BL_MK=0
WANT_VER=""
VERIFY_SHA=""
VERIFY_MODE=0
PRE_HEX=0
while [ $# -gt 0 ]; do
  case "$1" in
    --version)
      [ $# -ge 2 ] || { echo "FATAL: --version requires an argument (X.Y.Z)" >&2; exit 2; }
      WANT_VER="$2"; shift 2 ;;
    --keep-bootloader-makefiles) KEEP_BL_MK=1; shift ;;
    --prerelease-offered-to-customers) PRE_HEX=1; shift ;;
    --verify-publish)
      [ $# -ge 2 ] || { echo "FATAL: --verify-publish requires the full SHA of the cut" >&2; exit 2; }
      VERIFY_MODE=1; VERIFY_SHA="$2"; shift 2 ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done
# The option decides what the PRINTED publish command attaches, so it belongs
# to the cut that prints it. --verify-publish prints no command; accepting it
# there would let someone believe it changed what gets published.
if [ "$VERIFY_MODE" -eq 1 ] && [ "$PRE_HEX" -eq 1 ]; then
  echo "FATAL: --prerelease-offered-to-customers applies to the cut, which prints the publish commands; --verify-publish publishes nothing and takes no such option." >&2
  exit 2
fi

# --- locate repo root (script lives in tools/release/) ---
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$REPO"
# Inherited git location variables would make every git query describe some
# other repository or worktree while the compiler reads this one's files.
export GIT_NO_REPLACE_OBJECTS=1   # a local `git replace` must not stand in another tree for HEAD
for v in GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_COMMON_DIR GIT_ALTERNATE_OBJECT_DIRECTORIES; do
  [ -z "${!v:-}" ] || { echo "FATAL: $v is set in the environment, so git would describe another checkout than the one being built. Unset it and run again." >&2; exit 1; }
done
[ "$(cd "$(git rev-parse --show-toplevel)" && pwd -P)" = "$(pwd -P)" ] \
  || { echo "FATAL: git's top level is not this script's checkout ($(pwd -P)); refusing." >&2; exit 1; }
PRJ="firmware/daqifi.X"
CFG="$PRJ/nbproject/configurations.xml"
HEX="$PRJ/dist/default/production/daqifi.X.production.hex"
MAP="$PRJ/dist/default/production/daqifi.X.production.map"
VERSION_H="firmware/src/version.h"

say() { printf '\n=== %s ===\n' "$*"; }
die() { printf '\nFATAL: %s\n' "$*" >&2; exit 1; }

# --- version check ---
VER="$(grep -oE 'FIRMWARE_REVISION[[:space:]]+"[^"]+"' "$VERSION_H" | grep -oE '[0-9][^"]*')"
[ -n "$VER" ] || die "could not read FIRMWARE_REVISION from $VERSION_H"
if [ -n "$WANT_VER" ] && [ "$WANT_VER" != "$VER" ]; then
  die "version.h says '$VER' but --version was '$WANT_VER'. Bump version.h (via PR) first."
fi
ASSET_HEX="daqifi-nyquist-firmware-${VER}.hex"
ASSET_ZIP="daqifi-nyquist-firmware-${VER}.zip"
NOTES_PATH="docs/release-notes/RELEASE_NOTES_v${VER}.md"
NOTES_LOCAL=".cut_release-notes-v${VER}.md"
TITLE_LOCAL=".cut_release-title-v${VER}.txt"   # the release title, from the notes' first "# " heading
# Written beside the assets at packaging, never uploaded: the commit and hex
# digest of the cut that produced them, so an asset can never be credited to
# a commit it was not built from (assets survive a checkout of another commit).
ASSET_CUT="daqifi-nyquist-firmware-${VER}.cut"
# Every remote operation goes through gh, pinned to github.com, against the
# repository the release is published to. Not through git: `origin` may be a
# fork, and git's url.<x>.insteadOf can silently rewrite even a literal URL,
# so a git lookup could check one repository while gh publishes to another.
REPO_SLUG="daqifi/daqifi-nyquist-firmware"
GH_REPO="github.com/${REPO_SLUG}"
gh_api() { gh api --hostname github.com "$@"; }

# Echoes the commit tag v<VER> points to in the published repository, or
# nothing when there is no such tag. Dies when the answer is unknown, or when
# the tag is annotated (this process never creates one, so it is foreign).
# matching-refs is a prefix match (v1.0 also lists v1.0.1), hence the select.
remote_tag_commit() {
  local out
  out="$(gh_api "repos/${REPO_SLUG}/git/matching-refs/tags/v${VER}" \
           --jq ".[] | select(.ref == \"refs/tags/v${VER}\") | .object.type + \" \" + .object.sha" 2>&1)" \
    || die "could not ask ${REPO_SLUG} whether tag v${VER} exists (${out}); refusing rather than guessing."
  case "$out" in
    "") return 0 ;;
    "commit "*) printf '%s\n' "${out#commit }" ;;
    "tag "*) die "tag v${VER} in ${REPO_SLUG} is an annotated tag, which this process never creates; resolve it by hand." ;;
    *) die "unexpected answer for tag v${VER} in ${REPO_SLUG}: ${out}" ;;
  esac
}

# GitHub shows draft releases only to accounts with push access, so without it
# "release not found" is not evidence that no draft exists.
require_push_access() {
  local push
  command -v gh >/dev/null 2>&1 || die "gh is not installed, so whether a v${VER} release (or draft) exists cannot be checked."
  set +e
  push="$(gh_api "repos/${REPO_SLUG}" --jq .permissions.push 2>&1)"
  set -e
  [ "$push" = "true" ] || die "the gh account has no push access to ${REPO_SLUG} (got: ${push}), so it cannot see draft releases and cannot publish. Authenticate gh as a maintainer."
}

# A DRAFT release has no tag yet, but its assets are a cut someone made;
# replacing them is a decision, not a side effect of re-running the cut.
require_no_release() {
  local out rc
  set +e
  out="$(gh release view "v${VER}" --repo "$GH_REPO" --json isDraft --jq .isDraft 2>&1)"
  rc=$?
  set -e
  if [ $rc -eq 0 ] && [ "$out" = "true" ]; then
    die "a DRAFT v${VER} release already exists, holding an earlier cut. Delete the draft deliberately if this cut is to replace it."
  elif [ $rc -eq 0 ]; then
    die "a published v${VER} release already exists. Bump FIRMWARE_REVISION (via PR) before cutting."
  elif ! printf '%s' "$out" | grep -q 'release not found'; then
    die "could not ask GitHub whether a v${VER} release exists (gh: ${out}); refusing rather than guessing."
  fi
}

# Requires exactly one line starting with **<name>:** in the notes, so a
# duplicated header never passes; echoes that line.
notes_line() {
  local file="$1" name="$2" lines n
  # Counts every line containing the exact token **Name:**, whatever precedes
  # it (indent, list marker, blockquote, non-breaking space), and refuses a
  # matched line holding "<!--". Only that exact spelling is detected: another
  # Markdown form of a duplicate header, or a header in a multi-line comment or
  # code fence, is not. That limits only the prose: the tag and the assets are
  # bound by the exact HEAD, cut-record and digest checks, not by this guard.
  lines="$(grep -F "**${name}:**" "$file" || true)"
  n="$(printf '%s' "$lines" | grep -c '' || true)"
  [ "$n" = "1" ] || die "main's notes have ${n} lines containing '**${name}:**'; exactly one is required (see docs/RELEASE_NOTES_GUIDE.md)."
  case "$lines" in *'<!--'*) die "main's '**${name}:**' line is inside an HTML comment, so it would not be shown." ;; esac
  printf '%s\n' "$lines"
}
# The value of a header that names a hash: after the label, the line may hold
# exactly one run of 4+ hex digits, quoted or not, either case, and it must be
# the full N (40 for a commit, 64 for a sha256). So a superseded value beside
# its replacement is refused however either is written or abbreviated; shorter
# runs ("ed" in "attached") are prose.
notes_hash() {
  local line vals n
  line="$(notes_line "$1" "$2")"
  line="${line#*"**$2:**"}"
  vals="$(printf '%s\n' "$line" | grep -oiE '[0-9a-f]+' | awk 'length($0) >= 4' | tr 'A-F' 'a-f' || true)"
  n="$(printf '%s' "$vals" | grep -c '' || true)"
  [ "$n" = "1" ] && [ "${#vals}" -eq "$3" ] || die "main's '**$2:**' line must hold exactly one hex value, of $3 digits, and no other run of 4+ hex digits; it has ${n}:${line}"
  printf '%s\n' "$vals"
}

if [ "$VERIFY_MODE" -eq 1 ]; then
  say "Verifying v${VER} for publication from ${VERIFY_SHA}"
  printf '%s' "$VERIFY_SHA" | grep -qE '^[0-9a-f]{40}$' || die "--verify-publish needs the FULL 40-character SHA of the cut, got '${VERIFY_SHA}'."
  # The assets here were cut from this checkout's HEAD; a different SHA would
  # tag a commit whose build was never these assets.
  [ "$(git rev-parse HEAD)" = "$VERIFY_SHA" ] || die "this checkout is at $(git rev-parse HEAD), not ${VERIFY_SHA}: run --verify-publish from the checkout the cut was made in, with the SHA it was cut from."
  for a in "$ASSET_HEX" "$ASSET_ZIP" "$ASSET_CUT"; do
    [ -f "$a" ] && [ -r "$a" ] || die "$a is missing or unreadable here; run this from the checkout the cut was made in."
  done
  HEX_SHA="$(sha256sum < "$ASSET_HEX" | cut -c1-64)"
  printf '%s' "$HEX_SHA" | grep -qE '^[0-9a-f]{64}$' || die "could not hash $ASSET_HEX."
  [ "$(unzip -Z1 "$ASSET_ZIP" 2>/dev/null)" = "$ASSET_HEX" ] || die "$ASSET_ZIP does not hold exactly one entry, $ASSET_HEX."
  # The cut record binds these assets to the commit they were built from; HEAD
  # alone does not, because untracked assets survive a checkout.
  [ "$(cat "$ASSET_CUT")" = "$(printf 'commit %s\nhex %s' "$VERIFY_SHA" "$HEX_SHA")" ] \
    || die "$ASSET_CUT does not record a cut of ${VERIFY_SHA} producing this hex (it says: $(tr '\n' ' ' < "$ASSET_CUT")). These assets were not built from ${VERIFY_SHA}."
  ZIP_HEX_SHA="$(unzip -p "$ASSET_ZIP" "$ASSET_HEX" | sha256sum | cut -c1-64)"
  [ "$ZIP_HEX_SHA" = "$HEX_SHA" ] || die "the $ASSET_HEX inside $ASSET_ZIP differs from the one beside it (zip: ${ZIP_HEX_SHA}, hex: ${HEX_SHA})."
  # Read main's notes at one pinned commit, by SHA: an object, unlike a branch
  # or FETCH_HEAD, cannot change between the lookup and the read.
  MAIN_SHA="$(gh_api "repos/${REPO_SLUG}/commits/main" --jq .sha 2>&1)" \
    || die "could not read main's commit in ${REPO_SLUG} (${MAIN_SHA})."
  printf '%s' "$MAIN_SHA" | grep -qE '^[0-9a-f]{40}$' || die "unexpected answer for main's commit in ${REPO_SLUG}: ${MAIN_SHA}"
  # Inside this checkout, so a verification in a sibling worktree can never
  # overwrite the copy this one checked.
  NOTES_OUT="${REPO}/${NOTES_LOCAL}"
  gh_api -H "Accept: application/vnd.github.raw" "repos/${REPO_SLUG}/contents/${NOTES_PATH}?ref=${MAIN_SHA}" >| "$NOTES_OUT" \
    || die "could not read ${NOTES_PATH} at main (${MAIN_SHA}) in ${REPO_SLUG}."
  # The notes are published verbatim, so the template's candidate wording on
  # these two lines would become the public release's own description.
  # Assigned first, so a missing or duplicate line stops here: a die inside a
  # pipeline would only end that pipeline's subshell.
  N_DATE="$(notes_line "$NOTES_OUT" "Release date")"
  N_STATUS="$(notes_line "$NOTES_OUT" "Status")"
  printf '%s\n' "$N_DATE" | grep -qi 'not yet' \
    && die "main's '**Release date:**' line still says the release is not out (the template's text). Set the date in the post-cut notes PR before publishing."
  printf '%s\n' "$N_STATUS" | grep -qiE 'not yet|Candidate;' \
    && die "main's '**Status:**' line still holds the template's candidate text. Set the published status in the post-cut notes PR before publishing."
  # The release title is the notes' first "# " heading, never a placeholder.
  TITLE="$(grep -m1 '^# ' "$NOTES_OUT" | sed 's/^# *//; s/[[:space:]]*$//' || true)"
  [ -n "$TITLE" ] || die "main's notes have no '# ' heading to take the release title from."
  case "$TITLE" in *'<'*'>'*) die "main's notes heading still holds a template placeholder: ${TITLE}" ;; esac
  case "$TITLE" in *"v${VER}"*) ;; *) die "main's notes heading does not name v${VER}: ${TITLE}" ;; esac
  printf '%s' "$TITLE" >| "${REPO}/${TITLE_LOCAL}" || die "could not write ${TITLE_LOCAL}."
  N_SHA="$(notes_hash "$NOTES_OUT" "Release commit" 40)"
  N_HEX="$(notes_hash "$NOTES_OUT" "Published hex sha256" 64)"
  [ "$N_SHA" = "$VERIFY_SHA" ] || die "main's notes name Release commit '${N_SHA}', not ${VERIFY_SHA}: this is not the cut they release."
  [ "$N_HEX" = "$HEX_SHA" ] || die "main's notes give Published hex sha256 '${N_HEX}', but ${ASSET_HEX} hashes to ${HEX_SHA}: this is not the validated hex."
  require_push_access
  require_no_release
  T="$(remote_tag_commit)"
  [ -z "$T" ] || [ "$T" = "$VERIFY_SHA" ] || die "tag v${VER} already exists in ${REPO_SLUG} on ${T}, not ${VERIFY_SHA}; GitHub would attach this hex to that commit."
  echo "OK: v${VER} from ${VERIFY_SHA}, hex ${HEX_SHA}, notes (main ${MAIN_SHA}) written to ${NOTES_OUT}"
  [ -z "$T" ] || echo "NOTE: tag v${VER} already points at ${VERIFY_SHA}; skip the tag step and publish."
  exit 0
fi

say "Building release for FIRMWARE_REVISION $VER"

BRANCH="$(git rev-parse --abbrev-ref HEAD)"
# The commit the hex is cut from: the tag must go HERE, not on a main that has
# moved on since, or the tagged source will not rebuild to the attached hex.
SRC_SHA="$(git rev-parse HEAD)"
# ...and only if the tree is clean: a hex built from tracked changes is not
# reproducible from SRC_SHA, so there would be no commit to tag.
SRC_DIRTY="$(git status --porcelain --untracked-files=no)"
[ "$BRANCH" = "main" ] || echo "WARNING: not on main (on '$BRANCH') — releases are normally cut from main."
# Untracked files are ignored by the dirty check, but one under firmware/ can
# still be compiled in: a stray services/version.h shadows the real one for a
# quoted include. Gitignored build output does not show here.
# Ignored files count too under firmware/src (an .git/info/exclude entry hides
# a file from the plain check but not from the compiler); build output lives
# under firmware/daqifi.X, outside that path.
SRC_UNTRACKED="$( { git status --porcelain --untracked-files=all -- firmware/ | grep '^??'; \
                   git status --porcelain --ignored --untracked-files=all -- firmware/src | grep '^!!'; } || true)"

# --- preflight refusals, all BEFORE the linker flip and the build ---
# Each one fails closed: a cut that could replace a validated hex, tag the
# wrong source, or name assets for a version already released never starts.
# assume-unchanged (lowercase tag) and skip-worktree (S) entries are hidden
# from git status, so a file carrying either flag could differ from the commit
# while every status check reads clean.
SRC_FLAGGED="$(git ls-files -v | grep -E '^([a-z]|S) ' || true)"
[ -z "$SRC_FLAGGED" ] || die "these index entries are marked assume-unchanged or skip-worktree, which hides their changes from the clean-tree checks. Clear the flags (git update-index --no-assume-unchanged / --no-skip-worktree), then cut:
${SRC_FLAGGED}"
[ -z "$SRC_DIRTY" ] || die "the tree has tracked changes, so no commit rebuilds to this hex and there is no commit to tag. Commit or discard them, then cut from a clean tree:
${SRC_DIRTY}"
[ -z "$SRC_UNTRACKED" ] || die "untracked or ignored files under firmware/ could be compiled into the hex, which a checkout of this commit would not reproduce. Remove them, then cut:
${SRC_UNTRACKED}"
for a in "$ASSET_HEX" "$ASSET_ZIP" "$ASSET_CUT"; do
  [ ! -e "$a" ] || die "$a already exists here. It may be a validated cut's asset, and a new cut must never replace it under the same name: move it aside first."
done
# A published v<VER> has a tag; cutting again for it would attach a different
# hex to a version customers may already have.
# Assigned, not tested inline: only an assignment carries the subshell's die
# out under set -e, so an unanswerable lookup can never read as "no tag".
require_push_access
PRE_TAG="$(remote_tag_commit)"
[ -z "$PRE_TAG" ] || die "tag v${VER} already exists in ${REPO_SLUG}: that version is released. Bump FIRMWARE_REVISION (via PR) before cutting."
require_no_release

# Unique per-run temp files (safe under concurrent runs / multiple clones).
BACKUP_CFG="$(mktemp -t cut_release_cfg.XXXXXX)"
BUILD_LOG="$(mktemp -t cut_release_build.XXXXXX.log)"
ZIP_TMP=""
BUILD_STARTED=0   # #1767: set just before step 3 compiles with DAQIFI_BUILD_KIND=1
ASSETS_MADE=()    # #1767: release assets this run placed, quarantined if it then fails
CUT_COMPLETE=0    # #1767: set by the script's LAST line only; any other exit is a failed cut
# A failed cut's images go here, beside the build log it keeps, never into dist/
# or the repo root, where flash.sh or a publish step could pick them up.
FAILED_DIR="${BUILD_LOG%.log}.FAILED"

# >>>BEGIN #1767 build-kind helpers
# Extracted verbatim and run by tools/release/selftest_cut_release_build_kind.py.
# None calls die: each prints its own ERROR and returns nonzero, so the cleanup
# trap can use them and still finish restoring everything else.

# add_build_kind_macro IN OUT LINE: OUT is IN with ;DAQIFI_BUILD_KIND=1 appended
# inside the value="..." attribute on LINE, whatever the macro list ends in (a
# list ending in DAQIFI_TEST_HOOKS=0, as docs/RELEASE_PROCESS.md allows, used to
# defeat a sed that expected it to end in &quot;).
add_build_kind_macro() {
  if grep -q 'DAQIFI_BUILD_KIND' "$1"; then
    echo "ERROR (#1767): $1 already names DAQIFI_BUILD_KIND" >&2; return 1
  fi
  sed -e "${3}s/\(value=\"[^\"]*\)\"/\1;DAQIFI_BUILD_KIND=1\"/" "$1" > "$2" || return 1
  if [ "$(grep -c 'DAQIFI_BUILD_KIND=1' "$2")" -ne 1 ] \
     || ! sed -n "${3}p" "$2" | grep -q ';DAQIFI_BUILD_KIND=1"'; then
    echo "ERROR (#1767): the DAQIFI_BUILD_KIND=1 macro did not land on line $3" >&2
    return 1
  fi
}

# strip_build_kind_makefiles DIR: remove -DDAQIFI_BUILD_KIND=1 from every
# generated DIR/Makefile-*.mk, then confirm none names DAQIFI_BUILD_KIND at all.
# A makefile that kept it would make every later build say "release".
strip_build_kind_makefiles() {
  local f left r
  for f in "$1"/Makefile-*.mk; do
    [ -f "$f" ] || continue
    # grep: 0 = named, 1 = not named, anything else = could not read it.
    r=0; grep -q 'DAQIFI_BUILD_KIND' "$f" || r=$?
    [ "$r" -eq 1 ] && continue
    [ "$r" -eq 0 ] || { echo "ERROR (#1767): could not read $f" >&2; return 1; }
    sed -i -e 's/[[:space:]]*-DDAQIFI_BUILD_KIND=1\([[:space:]]\|$\)/\1/g' "$f" || return 1
  done
  r=0; left="$(grep -l 'DAQIFI_BUILD_KIND' "$1"/Makefile-*.mk 2>/dev/null)" || r=$?
  if [ "$r" -gt 1 ]; then
    echo "ERROR (#1767): could not read every makefile in $1 to confirm DAQIFI_BUILD_KIND is gone" >&2
    return 1
  fi
  if [ -n "$left" ]; then
    echo "ERROR (#1767): DAQIFI_BUILD_KIND is still in:" $left >&2
    return 1
  fi
}

# quarantine_failed DEST PATH...: move each PATH that exists into DEST, rename
# every .hex there *.FAILED-unverified.hex, and confirm no other .hex is left.
# The image of a failed cut says "release" and is not trusted, whether or not it
# had passed verification before the failure; it is kept as evidence, under a
# name and in a place nothing flashes from.
quarantine_failed() {
  local dest="$1" f h bad=0; shift
  for f in "$@"; do   # every path is tried, even after one fails
    [ -e "$f" ] || continue
    { mkdir -p "$dest" && mv "$f" "$dest/"; } || {
      echo "ERROR (#1767): could not move $f out of the way. Delete it: it is not a verified release." >&2
      bad=1; }
  done
  [ -d "$dest" ] || return "$bad"
  find "$dest" -type f -name '*.hex' ! -name '*.FAILED-unverified.hex' | while IFS= read -r h; do
    mv "$h" "${h%.hex}.FAILED-unverified.hex"
  done
  # The search's own failure is an error too: a find that cannot read part of
  # $dest may still have missed a .hex (no pipe, so pipefail cannot hide it).
  local left
  left="$(find "$dest" -type f -name '*.hex' ! -name '*.FAILED-unverified.hex')" || {
    echo "ERROR (#1767): could not search all of $dest for a .hex left unrenamed." >&2
    bad=1; }
  if [ -n "$left" ]; then
    echo "ERROR (#1767): a .hex in $dest could not be renamed FAILED:" $left >&2
    bad=1
  fi
  return "$bad"
}
# <<<END #1767 build-kind helpers

# --- 1. flip the default conf to bootloader-linked (include old_hv2_bootld.ld, keep p32MZ excluded) ---
say "Flipping default config to bootloader-linked (old_hv2_bootld.ld included)"
# Back up the pre-run file BEFORE arming the trap (reading $CFG is not a mutation),
# so cleanup() can always restore the exact pre-run state.
cp "$CFG" "$BACKUP_CFG"

# Restore the working tree on exit, even on failure. Armed BEFORE the first
# mutation (the sed below) so an early failure can never strand the
# bootloader-linked config on disk.
cleanup() {
  rc=$?   # capture the script's exit status FIRST, before anything resets $?
  # #1767: nothing may end this trap -- not a failed step, not a closed
  # stdout (SIGPIPE), not a second TERM/HUP/INT (whose `exit` trap would end
  # cleanup half-way) -- before it has put the tree back.
  set +e
  trap '' PIPE TERM HUP INT
  # #1767: success is CUT_COMPLETE, never inferred from rc: a signal can reach
  # here with rc 0. Set by any step below that cannot put the tree back;
  # every step still runs, and a cut that otherwise completed exits 3.
  RESTORE_FAILED=0
  say "Restoring configurations.xml (standalone default)"
  # Restore the EXACT pre-run file from our backup (preserves any uncommitted
  # local edits the user had); fall back to git only if the backup is missing.
  if [ -s "$BACKUP_CFG" ]; then
    cp "$BACKUP_CFG" "$CFG" \
      || { echo "  ERROR: could not restore $CFG; the pre-run copy is kept at $BACKUP_CFG"; RESTORE_FAILED=1; }
  else
    git checkout -- "$CFG" 2>/dev/null || true
  fi
  # #1767: objects compiled with DAQIFI_BUILD_KIND=1 must not reach the next
  # incremental bench build. MPLAB keeps an object whose flag file predates it,
  # and the regen does not rewrite an unchanged flag file. Only once this cut
  # has started compiling, and only in this tree. build/ goes on every such
  # exit: it holds only objects, and keeping them is the hazard. When the cut
  # completed, dist/ goes (the verified assets are in the repo root). Otherwise
  # dist/ and every asset this run placed are moved to $FAILED_DIR with each
  # .hex renamed FAILED: they say "release" without having passed verification,
  # so they are kept as evidence but out of reach of flash.sh and a publish step.
  # Placed by this run = recorded by put_asset AND the same file as its staged
  # .part (both still exist here: $ZIP_TMP is removed further down).
  local a placed=()
  for a in ${ASSETS_MADE[@]+"${ASSETS_MADE[@]}"}; do
    if [ -n "$ZIP_TMP" ] && [ "$a" -ef "$ZIP_TMP/${a##*/}.part" ]; then placed+=("$a"); fi
  done
  if [ "$BUILD_STARTED" -eq 1 ]; then
    rm -rf "$REPO/$PRJ/build" \
      || { echo "  ERROR (#1767): could not remove firmware/daqifi.X/build/ — delete it before the next bench build, or that build can link objects that say \"release\"."; RESTORE_FAILED=1; }
    if [ "$CUT_COMPLETE" -eq 1 ]; then
      rm -rf "$REPO/$PRJ/dist" \
        || { echo "  ERROR (#1767): could not remove firmware/daqifi.X/dist/, which holds a release image at the bench flash path. Delete it."; RESTORE_FAILED=1; }
    elif quarantine_failed "$FAILED_DIR" "$REPO/$PRJ/dist" ${placed[@]+"${placed[@]}"}; then
      [ ! -d "$FAILED_DIR" ] || echo "  the failed cut's images are in $FAILED_DIR, renamed *.FAILED-unverified.hex"
    else
      RESTORE_FAILED=1
    fi
  fi
  if [ "$KEEP_BL_MK" -eq 0 ]; then
    echo "  regenerating makefiles back to standalone (bench default)…"
    ( powershell.exe -Command "cd \"$(wslpath -w "$REPO/$PRJ")\"; & '$PRJGEN_WIN' -v ." ) >/dev/null 2>&1 \
      && echo "  standalone makefiles restored" \
      || { echo "  ERROR: regen-back failed — run the regen manually before the next bench build"; RESTORE_FAILED=1; }
  else
    echo "  --keep-bootloader-makefiles: on-disk makefiles remain bootloader-linked (regen before bench flashing)"
  fi
  # Whatever the regen did, and with --keep-bootloader-makefiles: no makefile
  # may leave here still saying release.
  if strip_build_kind_makefiles "$REPO/$PRJ/nbproject"; then
    echo "  DAQIFI_BUILD_KIND=1: not in any makefile"
  else
    RESTORE_FAILED=1
  fi
  [ "$RESTORE_FAILED" -eq 1 ] || rm -f "$BACKUP_CFG" \
    || echo "  WARNING: could not remove $BACKUP_CFG"
  if [ -n "$ZIP_TMP" ] && ! rm -rf "$ZIP_TMP"; then
    echo "  ERROR (#1767): could not remove $ZIP_TMP, which holds a release-named hex. Delete it."
    RESTORE_FAILED=1
  fi
  if [ "$CUT_COMPLETE" -eq 1 ]; then   # keep the build log only when the cut failed
    rm -f "$BUILD_LOG" || echo "  WARNING: could not remove $BUILD_LOG"
  fi
  if [ "$RESTORE_FAILED" -eq 1 ]; then
    printf '\nFATAL (#1767): the tree was NOT fully restored (see the ERROR lines above). Fix it before any other build.\n' >&2
  fi
  if [ "$CUT_COMPLETE" -ne 1 ]; then
    [ "$rc" -ne 0 ] || rc=1   # an exit before the last line is a failure, whatever $? said
    exit "$rc"
  fi
  [ "$RESTORE_FAILED" -eq 0 ] || exit 3
}
trap cleanup EXIT
# #1767: an untrapped TERM/HUP/INT ends bash at once and runs cleanup while the
# foreground step (the build) keeps going, so it can re-create build/ and dist/
# after cleanup. A trapped signal waits for that step to end first (bash defers
# the trap until the foreground command completes), then exits into cleanup.
trap 'exit 143' TERM; trap 'exit 129' HUP; trap 'exit 130' INT

# Assert the starting state with the SAME checker CI uses (#767, #769).
#
# This began as a hand-rolled grep that only ever inspected old_hv2_bootld.ld
# and assumed ex= sat on the line AFTER the path. Both assumptions were wrong.
# Nothing verified p32MZ2048EFM144.ld was excluded, so the flip below could turn
# ONE selected script into TWO. And configurations.xml contains both single-line
# and wrapped <item> forms (129 vs 35 today), so an MPLAB X regen that emitted
# these entries single-line would have aborted a perfectly valid release cut.
#
# check_build_config.py parses the file as XML, so attribute layout and ordering
# cannot fool it, and it exits 0 only for the state this script requires: no
# custom linker script selected in the default conf. It carries an 11-case
# selftest. Reusing it keeps ONE definition of "releasable state" rather than
# two that drift apart.
python3 "$REPO/tools/release/check_build_config.py" "$CFG" \
  || die "configurations.xml is not in a releasable state (detail above).
  Nothing has been modified — this check runs before the linker flip, and
  cleanup() restores the file from a per-run backup regardless. Fix the
  selection in MPLAB X (or by hand) and re-run; do NOT 'git checkout' the
  file unless you also mean to discard your own edits to it."

# Locate the default-conf old_hv2_bootld.ld ex= attribute and flip it.
#
# Format-agnostic for the same reason as above: take ex= from the item's own
# line when it is there, else the first ex= that follows. Scoped to the
# <conf name="default"> block and bounded a few lines past the item so a
# malformed file cannot run away.
EXLN="$(awk '
  /<conf name="default"/ {indef=1}
  indef && /<\/conf>/     {indef=0}
  indef && found && NR > found + 4 {exit}
  indef && /old_hv2_bootld\.ld"/ {found=NR; if ($0 ~ /ex="/) {print NR; exit} next}
  indef && found && /ex="/ {print NR; exit}
' "$BACKUP_CFG")"
[ -n "$EXLN" ] || die "could not locate the default-conf old_hv2_bootld.ld ex= attribute in $CFG"
EXLINE="$(sed -n "${EXLN}p" "$BACKUP_CFG")"
# Plain expansion rather than `grep -q ... <(sed ...)`: process substitution
# needs /dev/fd, which is not guaranteed in every environment this might run in,
# and reading the line once means the check and the error message cannot
# disagree about what was actually there.
case "$EXLINE" in
  *'ex="true"'*) : ;;
  *) die "expected ex=\"true\" at line $EXLN (got: $EXLINE)" ;;
esac
# Written FROM THE BACKUP, which must be the committed file: an edit made to
# the live file after the backup is overwritten here, not built in.
[ "$(git hash-object --path="$CFG" "$BACKUP_CFG")" = "$(git rev-parse "${SRC_SHA}:${CFG}")" ] \
  || die "configurations.xml changed after the clean-tree check and before the cut started, so this build would not be ${SRC_SHA}'s. Cut again."
# #1767: mark the build as the release tool's. DAQIFI_BUILD_KIND=1 goes on the
# default conf's own XC32 macro list (the line holding FORCE_BOOTLOADER_FLAG_VALUE),
# so the image reports identity.build "release"; version.h maps its absence to
# "development". Pinned by FLIPPED_CFG_HASH with the linker flip, restored with it.
MCLN="$(awk '/<conf name="default"/{d=1} d && /<\/conf>/{d=0} d && /FORCE_BOOTLOADER_FLAG_VALUE=/{print NR}' "$BACKUP_CFG")"
[ -n "$MCLN" ] && [ "$(printf '%s\n' "$MCLN" | wc -l)" -eq 1 ] \
  || die "expected one default-conf macro line holding FORCE_BOOTLOADER_FLAG_VALUE (#1767), found: ${MCLN:-none}"
FLIPPED_CFG="$(mktemp -t cut_release_flipped.XXXXXX)"
FLIPPED_EX="$(mktemp -t cut_release_flipped_ex.XXXXXX)"
sed -e "${EXLN}s/ex=\"true\"/ex=\"false\"/" "$BACKUP_CFG" > "$FLIPPED_EX"
add_build_kind_macro "$FLIPPED_EX" "$FLIPPED_CFG" "$MCLN" \
  || { rm -f "$FLIPPED_CFG" "$FLIPPED_EX"; die "could not add DAQIFI_BUILD_KIND=1 to the macro list on line $MCLN (#1767)"; }
rm -f "$FLIPPED_EX"
# Hashed from the content written, not re-read from the live file, so the
# baseline cannot absorb an edit made to the live file in between.
FLIPPED_CFG_HASH="$(git hash-object "$FLIPPED_CFG")"
cp "$FLIPPED_CFG" "$CFG"
rm -f "$FLIPPED_CFG"
echo "  old_hv2_bootld.ld -> included (line $EXLN)"
echo "  DAQIFI_BUILD_KIND=1 -> added (line $MCLN)"
# The flipped file is what the build uses; any later edit (a macro, an option)
# would build into the hex, so packaging re-checks this hash.

# --- 2. regenerate makefiles (Windows-side) ---
say "Regenerating makefiles from the flipped config (Windows prjMakefilesGenerator)"
powershell.exe -Command "cd \"$(wslpath -w "$REPO/$PRJ")\"; & '$PRJGEN_WIN' -v ." 2>&1 | tail -2
grep -q "old_hv2_bootld" "$PRJ/nbproject/Makefile-default.mk" \
  || die "Makefile-default.mk does not reference old_hv2_bootld.ld after regen — the flip didn't take"
grep -q "DAQIFI_BUILD_KIND=1" "$PRJ/nbproject/Makefile-default.mk" \
  || die "Makefile-default.mk does not carry DAQIFI_BUILD_KIND=1 after regen (#1767)"

# --- 3. clean build ---
say "Clean-building the bootloader-linked hex"
BUILD_STARTED=1
( cd "$PRJ" && rm -rf build dist && "$MAKE" -f nbproject/Makefile-default.mk CONF=default build -j"$(nproc)" ) \
  >"$BUILD_LOG" 2>&1 \
  || { tail -20 "$BUILD_LOG"; die "build failed (see $BUILD_LOG)"; }
[ -f "$HEX" ] || die "hex not produced: $HEX"
echo "  built: $HEX"

# --- 4. HARD-VERIFY the bootloader-linked layout (the whole point of this script) ---
say "Verifying bootloader-linked layout"
# Every check below and the packaging read ONE private snapshot of the build,
# by absolute path: dist/ is ignored and writable by anything, so a hex
# swapped there after verification must not be what gets packaged. The
# directory sits in the repo root so the assets can be hard-linked from it.
ZIP_TMP="$(mktemp -d "$REPO/.cut_release.XXXXXX")"
cp "$HEX" "$ZIP_TMP/verified.hex" || die "could not snapshot $HEX."
HEX="$ZIP_TMP/verified.hex"
HEX_SHA="$(sha256sum < "$HEX" | cut -c1-64)"
grep -qiE 'kseg0_program_mem[[:space:]]+0x0*9d000480' "$MAP" \
  || die "kseg0_program_mem origin is NOT 0x9d000480 — this is a STANDALONE build, DO NOT SHIP. (.map: $(grep -i 'kseg0_program_mem 0x' "$MAP" | head -1))"
echo "  .map kseg0_program_mem origin = 0x9d000480 OK"

# --- #909: the application must fit inside the LOWER program-flash panel ---
#
# The bootloader now erases only the lower panel (0x1D000000-0x1D0FFFFF) instead
# of the whole PFM, so that an in-app customer update stops destroying the four
# NVM settings pages at 0x9D1E0000 (TopLevel, WiFi credentials, factory and user
# ADC calibration) -- see nvm.c:APP_FlashErase and FRM DS60001193B Register 52-1.
#
# That fix is only correct while the application FITS in the lower panel. If the
# app ever grows past 1 MB, the bootloader would erase only the part of it that
# lives below 0x1D100000 and then program the rest into flash it never erased:
# the update silently produces a corrupt image on a customer device. Nothing in
# the build warns about it, which is exactly why it is gated here.
#
# Checked two independent ways, both fail-closed:
#   (a) the .map's total kseg0_program_mem usage, and
#   (b) the placement of the actual hex records (in the python block below),
# because (a) alone would pass a build whose bytes merely ADD UP to under 1 MB
# while a section sits high in the address space.
#
# The block between the two BEGIN/END markers is extracted verbatim and executed
# by tools/release/selftest_release_map_size.py, so it can be proven to fire on
# an oversized .map without cutting a release. Keep the markers.
# >>>BEGIN #909 lower-panel size guard
# `|| true` on both lookups is load-bearing, NOT defensive noise. The parent
# script runs under `set -euo pipefail`, so `VAR="$(grep … | head -1)"` with no
# match makes the pipeline exit 1 and bash aborts AT THE ASSIGNMENT -- the
# explicit `die` below never runs and the operator gets a bare exit 1 with no
# hint of why the release stopped. Verified by running it: the release still
# fails closed, but the diagnostic that explains the failure is lost, which is
# the entire value of these two lines.
USED_LINE="$(grep -iE 'Total[[:space:]]+kseg0_program_mem[[:space:]]+used' "$MAP" | head -1 || true)"
[ -n "$USED_LINE" ] || die "could not find 'Total kseg0_program_mem used' in $MAP — the #909 lower-panel size guard cannot run, so this build is UNVERIFIED. DO NOT SHIP. (A toolchain change may have renamed the line; fix this check, do not delete it.)"
USED_HEX="$(printf '%s\n' "$USED_LINE" | grep -oiE '0x[0-9a-f]+' | head -1 || true)"
[ -n "$USED_HEX" ] || die "could not parse a hex size out of the .map usage line — DO NOT SHIP. (line: $USED_LINE)"
USED=$(( USED_HEX ))
# The budget is NOT the full megabyte. A bootloader-linked image starts at the
# linked origin 0x9D000480 -- asserted a few lines above, so this offset is a
# fact about the build being packaged, not an assumption -- and the first
# upper-panel address is 0x9D100000. The space below it is therefore
# 0x100000 - 0x480 = 0xFFB80 bytes. Comparing against the full 0x100000 would
# pass an image whose last 0x480 bytes already sit in the upper panel.
#
# `used` is a byte TOTAL, not a top address, so this is exact only while the
# sections are contiguous from the origin. That is why it is not the only
# check: the hex-record placement test below is the authoritative one, and it
# reads actual addresses. This check earns its place by failing EARLY and by
# naming a number a maintainer can watch trending.
LOWER_PANEL_BYTES=$(( 0x100000 ))
BL_ORIGIN_OFFSET=$(( 0x480 ))
LOWER_PANEL_LIMIT=$(( LOWER_PANEL_BYTES - BL_ORIGIN_OFFSET ))
if [ "$USED" -gt "$LOWER_PANEL_LIMIT" ]; then
  die "application uses $USED bytes ($USED_HEX) of kseg0_program_mem, more than the $LOWER_PANEL_LIMIT bytes available below the upper flash panel (0x100000 panel minus the 0x480 bootloader-linked origin offset). The bootloader erases only the LOWER FLASH PANEL (#909), so an in-app update of this image would program unerased flash and brick the device. DO NOT SHIP. Either shrink the application or revisit the #909 erase strategy (page erase is the documented fallback). (.map line: $USED_LINE)"
fi
printf '  .map kseg0_program_mem used = %s (%d B) of %d available below the upper panel — fits the lower panel OK (%d%% used)\n' \
  "$USED_HEX" "$USED" "$LOWER_PANEL_LIMIT" "$(( USED * 100 / LOWER_PANEL_LIMIT ))"
# <<<END #909 lower-panel size guard

python3 - "$HEX" <<'PY' || die "hex layout verification failed — DO NOT SHIP"
import sys
spans=[]; base=0; saw_eof=False   # spans: (start, end_exclusive)
mem={}                             # #1767: start -> data bytes
with open(sys.argv[1]) as f:
    for raw in f:
        line=raw.strip()
        if not line.startswith(':'): continue
        ln=int(line[1:3],16); off=int(line[3:7],16); rt=int(line[7:9],16)
        if rt==0x01:      # End Of File
            saw_eof=True; break
        elif rt==0x04:    # Extended Linear Address
            base=int(line[9:13],16)<<16
        elif rt==0x02:    # Extended Segment Address
            base=int(line[9:13],16)<<4
        elif rt==0x00:    # Data
            start=base+off; spans.append((start, start+ln))
            mem[start]=bytes.fromhex(line[9:9+2*ln])
ok=True
def chk(cond,msg):
    global ok
    print(("  OK  " if cond else "  FAIL")+" "+msg); ok=ok and cond
chk(saw_eof, "EOF record present")
if not spans:
    chk(False, "no data records found in hex"); sys.exit(1)
spans.sort()
lo=spans[0][0]
# #1767: no byte may be written twice. The checks below read `mem` keyed by
# record start, so a later record at an address already written would replace
# what verification sees (a short duplicate could hide the development marker)
# while the bootloader programs both. XC32 never emits one; refuse any.
chk(all(e > s for s,e in spans), 'no zero-length data record (one would replace the bytes at its address in what is checked here, and program nothing)')
overlaps=[(a,b,c) for (a,b),(c,_d) in zip(spans, spans[1:]) if c < b]
chk(not overlaps, 'no two data records overlap' + (
    '' if not overlaps else ' -- %d overlap(s), first at 0x%08X' % (len(overlaps), overlaps[0][2])))
RESET_LO=0x1D000000; RESET_HI=0x1D000480
reset_bytes=0
for s,e in spans:
    # Count only the bytes inside [RESET_LO, RESET_HI) — intersection length,
    # so a record straddling the 0x1D000480 boundary is counted correctly.
    isect=min(e,RESET_HI)-max(s,RESET_LO)
    if isect>0: reset_bytes+=isect
# Rule 984830: a data record must START exactly at 0x1D000480 (the bulk origin).
# The lowest record start at/after RESET_HI must BE RESET_HI — a record that
# merely straddles the boundary (starts before, ends after) does NOT satisfy this.
bulk_starts=sorted(s for s,e in spans if s>=RESET_HI)
chk(lo==RESET_LO, f"lowest phys addr 0x{lo:08X} == 0x1D000000")
chk(reset_bytes==408, f"reset vector [0x1D000000,0x1D000480) = {reset_bytes} bytes == 408")
chk(bool(bulk_starts) and bulk_starts[0]==RESET_HI, f"bulk starts at 0x{(bulk_starts[0] if bulk_starts else 0):08X} == 0x1D000480")
# #764: NOTHING may live in boot flash. The bootloader can only write program
# flash 0x9D000000-0x9D1FFFFF, so any record at or above 0x1FC00000 is SILENTLY
# DROPPED by the in-field updater -- the hex verifies fine, the device accepts
# the update, and the dropped content simply never arrives. That is how a bench
# image and a fielded image diverge with nobody seeing it: the config words stay
# whatever the bootloader burned, permanently (erratum #45, RTSP of
# Configuration Words, no workaround).
#
# A bootloader-linked build has no boot-flash records at all, so this must be
# zero. If it is not, the hex is a standalone build wearing the right reset
# vector, and shipping it means shipping content the customer cannot receive.
BOOT_FLASH_LO=0x1FC00000
boot_records=[(a,b) for a,b in spans if b>BOOT_FLASH_LO]
boot_bytes=sum(b-max(a,BOOT_FLASH_LO) for a,b in boot_records)
boot_msg='no records at/above 0x1FC00000 (boot flash)'
if boot_records:
    # Report the first OFFENDING address, not the span start: a span may
    # straddle the boundary (start below 0x1FC00000, end above), and printing
    # its start contradicts the message and points at an address that is not
    # the problem.
    boot_msg += ' -- found %d span(s), %d byte(s), first offending addr 0x%08X' % (
        len(boot_records), boot_bytes, max(boot_records[0][0], BOOT_FLASH_LO))
chk(not boot_records, boot_msg)

# #909: EVERY record must land in the LOWER program-flash panel.
#
# The bootloader erases only 0x1D000000-0x1D0FFFFF now, so that a customer
# update stops wiping the NVM settings pages at 0x1D1E0000. Anything this hex
# places at or above 0x1D100000 would therefore be programmed into flash the
# bootloader never erased -- a silent corrupt-image update on a customer
# device. It is also the address range the settings pages themselves live in.
#
# This is the placement half of the guard; the .map usage half is in
# cut_release.sh above. A size check alone cannot catch a section that is small
# but sits high, and an address check alone cannot explain WHY a build is too
# big, so both run.
UPPER_PANEL_LO=0x1D100000
upper_records=[(a,b) for a,b in spans if b>UPPER_PANEL_LO]
upper_msg='no records at/above 0x1D100000 (upper flash panel — #909 erases only the lower panel)'
if upper_records:
    upper_bytes=sum(b-max(a,UPPER_PANEL_LO) for a,b in upper_records)
    upper_msg += ' -- found %d span(s), %d byte(s), first offending addr 0x%08X' % (
        len(upper_records), upper_bytes, max(upper_records[0][0], UPPER_PANEL_LO))
chk(not upper_records, upper_msg)
# #1767: the image must report identity.build "release". SCPIInterface.c emits
# the field as ONE literal, so the bytes appear contiguously; a NUL marks each
# address gap so text cannot match across two separate records.
blob=bytearray(); end=None
for a in sorted(mem):
    if end is not None and a!=end: blob+=b"\0"
    blob+=mem[a]; end=a+len(mem[a])
chk(b'"build":"release",' in blob and b'"build":"development",' not in blob,
    'image reports identity.build "release" (DAQIFI_BUILD_KIND=1 reached the build -- #1767)')
sys.exit(0 if ok else 1)
PY

# --- 5. package assets ---
say "Packaging assets"
# The source must still be SRC_SHA: a pull or checkout during the build would
# make the hex come from a commit other than the one the printed command tags.
# configurations.xml is excluded because this script flipped it.
[ "$(git rev-parse HEAD)" = "$SRC_SHA" ] || die "HEAD moved during the cut (was ${SRC_SHA}, now $(git rev-parse HEAD)); the build does not match the commit it would be tagged on. Cut again."
NOW_DIRTY="$(git status --porcelain --untracked-files=no -- . ":(exclude)${CFG}")"
[ -z "$NOW_DIRTY" ] || die "tracked files changed during the cut, so no commit rebuilds to this hex. Cut again from a clean tree:
${NOW_DIRTY}"
NOW_UNTRACKED="$( { git status --porcelain --untracked-files=all -- firmware/ | grep '^??'; \
                   git status --porcelain --ignored --untracked-files=all -- firmware/src | grep '^!!'; } || true)"
[ -z "$NOW_UNTRACKED" ] || die "untracked files appeared under firmware/ during the cut and could be in the hex. Remove them and cut again:
${NOW_UNTRACKED}"
# configurations.xml is excluded above because this script flips it, so check
# the copy it started from: an edit made before the backup (a macro, an option)
# would build into the hex while the flip-checker still passes.
[ "$(git hash-object --path="$CFG" "$BACKUP_CFG")" = "$(git rev-parse "${SRC_SHA}:${CFG}")" ] \
  || die "configurations.xml changed after the clean-tree check and before the cut started, so this build is not ${SRC_SHA}'s. Cut again."
[ "$(git hash-object "$CFG")" = "$FLIPPED_CFG_HASH" ] \
  || die "configurations.xml changed during the cut, after the linker flip, so the build may not be ${SRC_SHA}'s. Cut again."
# Each asset is written complete to a private temp file beside it, then
# hard-linked into place: link() fails if the name exists, so an asset that
# appeared during the cut is never replaced, and the name never refers to a
# partial file. Nothing is written through the final name.
put_asset() {
  cp "$1" "$ZIP_TMP/$2.part" || die "could not stage $2."
  # #1767: recorded BEFORE the link. A TERM/HUP/INT that lands during ln runs
  # its trap before the next command, so a record made after ln could be
  # missed. cleanup() counts a recorded name as placed only if it is this
  # .part, so a name that existed before (which ln refuses) is never moved.
  ASSETS_MADE+=("$PWD/$2")
  ln "$ZIP_TMP/$2.part" "$2" 2>/dev/null || die "$2 appeared during the cut; it was not replaced. Move it aside and cut again."
}
[ "$(sha256sum < "$HEX" | cut -c1-64)" = "$HEX_SHA" ] || die "the verified snapshot of the build changed; refusing to package it."
put_asset "$HEX" "$ASSET_HEX"
( cd "$ZIP_TMP" && cp "$HEX" "$ASSET_HEX" && zip -q "$ASSET_ZIP" "$ASSET_HEX" ) || die "could not zip $ASSET_HEX."
put_asset "$ZIP_TMP/$ASSET_ZIP" "$ASSET_ZIP"
[ "$(sha256sum < "$ASSET_HEX" | cut -c1-64)" = "$HEX_SHA" ] || die "$ASSET_HEX does not match the verified build."
[ "$(unzip -Z1 "$ASSET_ZIP")" = "$ASSET_HEX" ] && [ "$(unzip -p "$ASSET_ZIP" "$ASSET_HEX" | sha256sum | cut -c1-64)" = "$HEX_SHA" ] \
  || die "$ASSET_ZIP does not hold exactly the verified build."
printf 'commit %s\nhex %s\n' "$SRC_SHA" "$HEX_SHA" > "$ZIP_TMP/cut.record"
put_asset "$ZIP_TMP/cut.record" "$ASSET_CUT"
echo "  $ASSET_HEX  ($(stat -c%s "$ASSET_HEX") bytes)"
echo "  $ASSET_ZIP  ($(stat -c%s "$ASSET_ZIP") bytes)"

# --- 6. hand off the irreversible step ---
# >>>BEGIN #1742 publish hand-off
# Prints the publish commands; runs nothing (selftest_cut_release_prerelease.py
# runs this block with a gh that fails if called).
#
# Who is offered a build is decided by the .hex, not by --prerelease (#1742):
# daqifi-app asks for prereleases (GetLatestReleaseAsync(includePreRelease:
# true), FirmwareUpdateCoordinator.cs and FirmwareDialogViewModel.cs), and
# Daqifi.Core 2.4.0's FindLatestRelease (GitHubFirmwareDownloadService.cs)
# drops any release without an asset ending ".hex" BEFORE it compares
# versions, then takes the highest version. So a pre-release with no .hex is
# never offered and hides nothing; one with a .hex is offered to everyone
# while it is the highest version.
if [ "$PRE_HEX" -eq 1 ]; then
  PRE_ASSETS="\"${ASSET_HEX}\" \"${ASSET_ZIP}\""
  PRE_HEADING="(b) PRE-RELEASE WITH .hex (--prerelease-offered-to-customers):
         CUSTOMERS WILL BE OFFERED THIS FIRMWARE. The in-app updater offers the
         highest-versioned release that has a .hex, pre-releases included, so
         every customer whose app checks for updates is offered v${VER} for as
         long as it is the highest version:"
else
  PRE_ASSETS="\"${ASSET_ZIP}\""
  PRE_HEADING="(b) PRE-RELEASE / soak tier, NO .hex attached, so the in-app updater does
         NOT offer it, even if it is later turned into a full release on
         GitHub (the .zip holds the hex for testers who flash by hand).
         To offer a pre-release to customers, bump the version and cut it
         with --prerelease-offered-to-customers. Publish (b) with:"
fi
cat <<EOF

================================================================================
Bootloader-linked v${VER} hex built, VERIFIED, and packaged. Next (manual):

  1. Publish IMMEDIATELY after verifying, from this checkout, as ONE chain:
     each step runs only if the one before it succeeded. --verify-publish
     writes MAIN's copy of the notes (the final merged text; the copy in this
     checkout is an earlier draft) to ${NOTES_LOCAL} and checks the header
     lines, the hex and zip against them, and that no v${VER} release or
     foreign v${VER} tag exists. The refs API then creates the tag on the
     cut's commit and refuses if a v${VER} tag already exists, which is what
     stops a tag that appeared after the check: GitHub would otherwise ignore
     --target and attach this hex to that commit. --verify-tag stops gh from
     creating a tag of its own, and --target ${SRC_SHA} covers the moment
     after gh's own check: if the tag were deleted then, GitHub would create
     it again on ${SRC_SHA} instead of on main. PICK ONE; the attached .hex,
     not the flags, decides who gets the build.

     (a) FULL release — the in-app updater WILL offer it to customers:
       bash tools/release/cut_release.sh --verify-publish ${SRC_SHA} \\
       && gh api --hostname github.com -X POST repos/${REPO_SLUG}/git/refs \\
            -f ref=refs/tags/v${VER} -f sha=${SRC_SHA} >/dev/null \\
       && gh release create v${VER} --repo ${GH_REPO} --verify-tag --target ${SRC_SHA} \\
            --title "\$(cat ${TITLE_LOCAL})" \\
            --notes-file ${NOTES_LOCAL} --latest \\
            "${ASSET_HEX}" "${ASSET_ZIP}" \\
       && t="\$(gh api --hostname github.com repos/${REPO_SLUG}/git/ref/tags/v${VER} --jq .object.sha)" \\
       && { [ "\$t" = ${SRC_SHA} ] && echo "PUBLISHED v${VER} on ${SRC_SHA}" \\
            || { echo "STOP: tag v${VER} now points at \$t, not ${SRC_SHA}: someone moved it. Turn the release into a draft at once."; false; }; }

     ${PRE_HEADING}
       bash tools/release/cut_release.sh --verify-publish ${SRC_SHA} \\
       && gh api --hostname github.com -X POST repos/${REPO_SLUG}/git/refs \\
            -f ref=refs/tags/v${VER} -f sha=${SRC_SHA} >/dev/null \\
       && gh release create v${VER} --repo ${GH_REPO} --verify-tag --target ${SRC_SHA} \\
            --prerelease \\
            --title "\$(cat ${TITLE_LOCAL})" \\
            --notes-file ${NOTES_LOCAL} \\
            ${PRE_ASSETS} \\
       && t="\$(gh api --hostname github.com repos/${REPO_SLUG}/git/ref/tags/v${VER} --jq .object.sha)" \\
       && { [ "\$t" = ${SRC_SHA} ] && echo "PUBLISHED v${VER} on ${SRC_SHA}" \\
            || { echo "STOP: tag v${VER} now points at \$t, not ${SRC_SHA}: someone moved it. Turn the release into a draft at once."; false; }; }

     The last step re-reads the tag: GitHub ignores --target for a tag that
     exists, so if a maintainer moved the tag between its creation and the
     release, the release would sit on that commit. That cannot be prevented
     from here, only caught at once; a STOP means retract the release.

     If --verify-publish reports that the tag already points at this commit
     (a re-run after a failed create), drop the gh api line from the chain.

     Note: the in-app updater (daqifi-app, Daqifi.Core 2.4.0) takes the
     HIGHEST VERSION among the non-draft releases that have a .hex asset,
     PRE-RELEASES INCLUDED. A .hex attached to any release, pre-release or
     not, offers that build to customers while it is the highest version;
     --prerelease does not hold it back. Only (a), and (b) cut with
     --prerelease-offered-to-customers, reach customers. The tag
     is ${SRC_SHA}, the commit this hex was cut from, never a branch name:
     main or release/v${VER} can move, and a tag on a later commit would not
     rebuild to the attached .hex (see #906).

  2. Verify what the in-app updater will offer: the HIGHEST VERSION among
     the non-draft releases with hex=true, pre-releases included. This lists
     every non-draft release, newest first, not highest first, so read the
     versions:
       gh api --hostname github.com repos/${REPO_SLUG}/releases \\
         --jq '.[] | select(.draft==false) |
               "\\(.tag_name) prerelease=\\(.prerelease) hex=\\([.assets[].name]|map(select(endswith(".hex")))|length>0)"'
     After (a), v${VER} must show prerelease=false hex=true and be the highest
     hex=true version. After (b) without the option it shows hex=false, and the
     highest hex=true version is still the current full release.

The working tree (configurations.xml + makefiles) is restored on exit.
The two asset files and ${ASSET_CUT} (the cut record --verify-publish reads;
never uploaded) are left in the repo root — delete them after publishing
(they are build artifacts, not tracked).
================================================================================
EOF
# <<<END #1742 publish hand-off
CUT_COMPLETE=1   # #1767: keep this the LAST line; cleanup treats any exit before it as a failed cut
