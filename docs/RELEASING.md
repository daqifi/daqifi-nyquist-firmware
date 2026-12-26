# Cutting a firmware release

This is the end-to-end process for shipping a new firmware version. The
load-bearing, error-prone part — building a **bootloader-linked** hex (so it
doesn't clobber the bootloader on customer devices) and proving its layout —
is automated by [`tools/release/cut_release.sh`](../tools/release/cut_release.sh).

> ⚠️ **The single most important rule:** the shipped `.hex` must be linked with
> `old_hv2_bootld.ld` (application at **`0x9D000480`**), NOT the default
> standalone bench layout (`0x9D000000`). A standalone hex flashed onto a
> customer device **overwrites the bootloader** and bricks the field-update
> path. The default MPLAB X `default` config is the standalone layout; the
> release build flips one linker-script flag. `cut_release.sh` does the flip and
> **hard-fails** if the resulting hex isn't bootloader-linked.

## Prerequisites

- MPLAB X v6.30 + XC32 v4.60 (see `CLAUDE.md` → Build Instructions).
- WSL with `powershell.exe` reachable (the makefile regen runs Windows-side —
  the Linux `prjMakefilesGenerator` fails with "Device pack missing").
- `gh` authenticated to `daqifi/daqifi-nyquist-firmware`.
- All feature PRs for the release already merged to `main` and **hardware-validated**.

## Steps

### 1. Land all feature work on `main`
Merge every PR that belongs in the release. Don't cut from a feature branch.

### 2. Bump the version (via PR)
`FIRMWARE_REVISION` in `firmware/src/version.h` is the single source of truth
(it's what `*IDN?` reports and what the app's updater compares). Bump it on a
branch, open a PR, merge it. Direct pushes to `main` are blocked by branch
protection by design.

### 3. Write the release notes
`docs/release-notes/RELEASE_NOTES_v<VERSION>.md`. Follow the existing files'
shape: headline, Highlights (per issue), "All changes since v<prev>", and a
**Validation (hardware)** section with the bench serial and concrete results.
Commit it (it can ride in the same PR as the version bump, or its own).

### 4. Build + verify + package the bootloader-linked hex
From the repo root of a **clean checkout of the release commit**: the tip of
`main` once the version bump has merged, for a first cut; the commit that
`main`'s copy of the notes names on its **Release commit** line, for anything after that.

⚠ **Never re-cut a version from a `main` that has moved past its release
commit.** `version.h` still carries the version, so the script's version check
passes, and the build is an image no gate ran on. Before it builds, the script
refuses a tree with tracked changes, index entries marked assume-unchanged or skip-worktree (which hide changes from `git status`), untracked files under `firmware/`, or ignored files under `firmware/src`,
release-named `.hex`/`.zip` already at the repo root, a `v<VERSION>` tag in the
published repository, an existing `v<VERSION>` release, draft included, and a
`gh` account without push access (which cannot see drafts). After the build it
refuses again if `HEAD` moved, a tracked file changed, an untracked file
appeared under `firmware/`, or `configurations.xml` was edited after the linker
flip (the flip itself is written from the checked, committed copy, so an earlier
edit is overwritten rather than built in), and it never overwrites an asset that appeared during the build. It cannot tell that a clean checkout is the wrong commit, and it
does not defend against another process writing into the checkout while the
cut or the publish runs (a file swapped between a check and its use cannot be
caught from inside the same checkout): cut and publish from a checkout nothing
else is using. If
those assets already exist, compare `sha256sum daqifi-nyquist-firmware-<VERSION>.hex`
with the **Published hex sha256** line in `main`'s copy of the notes, and check that
`daqifi-nyquist-firmware-<VERSION>.cut` (the cut record written beside the assets, never
uploaded) names the release commit; if both match, you already have the validated asset
and there is nothing to cut. Assets survive a checkout of another commit, so the
record, not `HEAD`, says which commit they came from.

```bash
bash tools/release/cut_release.sh --version <VERSION>
```

This:
1. flips the `default` config to include `old_hv2_bootld.ld` (keeps
   `p32MZ2048EFM144.ld` excluded),
2. regenerates the makefiles (Windows-side),
3. clean-builds,
4. **hard-verifies** the layout — `.map` `kseg0_program_mem` origin
   `0x9d000480`, lowest physical address `0x1D000000`, a ~408-byte `.reset`
   vector in `[0x1D000000, 0x1D000480)`, and the code bulk starting at
   `0x1D000480`. If any check fails it aborts (it will not let you ship a
   standalone hex),
5. packages `daqifi-nyquist-firmware-<VERSION>.hex` + `.zip`,
6. restores the working tree (reverts the config flip and regenerates the
   standalone makefiles so the next bench `make`/flash isn't a ship-layout
   build).

### 5. Publish (irreversible)
`cut_release.sh` prints the publish as ONE command chain; run it from the checkout the cut was made in. Each step runs only if the one before it succeeded, so a failed check can never be followed by a tag or a release.

1. **Verify, immediately before publishing:** `cut_release.sh --verify-publish <RELEASE_COMMIT>`. Publish only if it prints `OK`. It refuses unless the checkout's `HEAD` is `<RELEASE_COMMIT>` and the cut record beside the assets names `<RELEASE_COMMIT>` and the `.hex`'s digest: assets survive a checkout of another commit, so `HEAD` alone does not prove where they came from. It writes `main`'s copy of the notes, the final merged text, to `.cut_release-notes-v<VERSION>.md` inside the checkout (so a sibling worktree cannot overwrite it), read from the published repository at one pinned commit; a checkout of the release commit carries an earlier draft. Every remote lookup goes through `gh` pinned to `github.com`, never through git, whose `origin` may be a fork and whose `url.<x>.insteadOf` can rewrite even a literal URL. It checks that each of the four header names appears on exactly one line (every line containing the exact token `**Name:**` counts, whatever precedes it, and a matched line holding `<!--` is refused; only that exact spelling is detected, so another Markdown form of a duplicate header, or one inside a multi-line comment or code fence, is not; that limits only the prose, since the tag and assets are bound by the exact equality checks below); that **Release date** and **Status** no longer hold the template's candidate text, because the notes are published verbatim; that **Release commit**, after its label, holds exactly one run of 4+ hex digits, a full 40-digit SHA, and it is the cut's; that **Published hex sha256** likewise holds exactly one, a full 64-digit digest, and it is the `.hex`'s; that the notes' first `# ` heading names `v<VERSION>` and holds no `<...>` placeholder (it becomes the release title, written to `.cut_release-title-v<VERSION>.txt`); that the `.zip` holds exactly that `.hex`, and that no `v<VERSION>` release (draft included) or `v<VERSION>` tag on another commit exists. Anything else stops it: the asset is not known to be the validated one.
2. **Create the tag on the cut's commit** through GitHub's refs API. `<RELEASE_COMMIT>` is the **full SHA** of the commit the `.hex` was cut from, never a branch name: `main` (or a release branch) moves, and a tag on a later commit sits on source that does not rebuild to the attached `.hex`. GitHub refuses to create a ref that already exists, so a `v<VERSION>` tag on another commit that appeared after step 1 stops here; `--target` cannot protect against it, because GitHub ignores `--target` for an existing tag. If step 1 reported that the tag already points at this commit (a re-run after a failed create), drop the `gh api` line from the chain.
3. **Publish against that tag**, then re-read the tag. Publish with `--verify-tag`, so `gh` never creates a tag of its own, and `--target <RELEASE_COMMIT>`, so that if the tag were deleted after `gh`'s own check, GitHub would recreate it on the cut's commit rather than on `main`. The re-read catches the one case nothing here can prevent: a maintainer moving the tag between its creation and the release, after which GitHub (which ignores `--target` for an existing tag) attaches the release to the moved tag. A `STOP` means retract the release at once.

`cut_release.sh` prints two chains: (a) the full release, with the `.hex` and `.zip`, and (b) a pre-release. By default (b) attaches **only the `.zip`**, so the in-app updater never offers it. Testers flash the `.hex` inside the zip by hand. A pre-release with no `.hex` hides nothing either: the updater skips it and keeps offering the highest release that has a `.hex`. To publish a pre-release that **customers will be offered**, cut with `--prerelease-offered-to-customers`; (b) then attaches the `.hex` too (#1742).

A full release, and a pre-release cut with the option, attaches **both** a raw `.hex`
(REQUIRED — the DAQiFi app's in-app updater selects the main-firmware asset by
`name.EndsWith(".hex")`; a release with no `.hex` is skipped) and a `.zip`
(archival; also the shape the WiFi-firmware path expects):

```bash
bash tools/release/cut_release.sh --verify-publish <RELEASE_COMMIT> \
&& gh api --hostname github.com -X POST repos/daqifi/daqifi-nyquist-firmware/git/refs \
     -f ref=refs/tags/v<VERSION> -f sha=<RELEASE_COMMIT> >/dev/null \
&& gh release create v<VERSION> --repo github.com/daqifi/daqifi-nyquist-firmware --verify-tag --target <RELEASE_COMMIT> \
     --title "$(cat .cut_release-title-v<VERSION>.txt)" \
     --notes-file .cut_release-notes-v<VERSION>.md --latest \
     "daqifi-nyquist-firmware-<VERSION>.hex" "daqifi-nyquist-firmware-<VERSION>.zip" \
&& t="$(gh api --hostname github.com repos/daqifi/daqifi-nyquist-firmware/git/ref/tags/v<VERSION> --jq .object.sha)" \
&& { [ "$t" = <RELEASE_COMMIT> ] && echo "PUBLISHED" || { echo "STOP: the tag was moved to $t; turn the release into a draft at once"; false; }; }
```

### 6. Verify the updater will pick it up
The DAQiFi app (`daqifi-app`) takes the **highest version** among the non-draft releases that
**have a `.hex` asset**. **Prereleases count too**, so a prerelease with a `.hex` reaches
customers. Confirm that the new tag qualifies and that no higher version is listed:

```bash
gh api repos/daqifi/daqifi-nyquist-firmware/releases \
  --jq '.[] | select(.draft==false) |
        "\(.tag_name) prerelease=\(.prerelease) hex=\([.assets[].name]|map(select(endswith(".hex")))|length>0)"' | head -5
```

After a full release (a), the top line should be your new tag with `prerelease=false hex=true`. After a default pre-release (b), your new tag shows `prerelease=true hex=false`, and the highest version with `hex=true` should still be the current full release.

### 7. Clean up
Delete the two asset files from the repo root (they're build artifacts, not
tracked). `cut_release.sh` leaves them for the `gh release create` step.

## Why the hex shape is checked so precisely

Every shipped release (v3.4.4 / v3.4.6b1 / v3.5.0 / v3.6.0 / v3.6.1 / v3.6.2)
has an identical *shape* — only the top address grows with code size:

| Property | Expected |
|---|---|
| `.map` `kseg0_program_mem` origin | `0x9d000480` |
| Lowest physical address (hex) | `0x1D000000` |
| Bytes in `[0x1D000000, 0x1D000480)` (`.reset` vector) | 408 |
| Code bulk starts at | `0x1D000480` |

A standalone build instead starts the bulk at `0x1D000000` and has no
bootloader gap — visually similar in a casual glance, catastrophic in the
field. The verification in `cut_release.sh` is the guardrail.
