# Release packaging

> Split out of `CLAUDE.md` on 2026-09-10. That file is loaded into **every turn of
> every agent**, and at ~38k tokens it was ~13% of all token spend; this material is
> reference — needed when you work in this area, not on every task. **It is
> unchanged, not summarised.** Read it in full before changing anything it
> describes, and update it here rather than re-adding it to `CLAUDE.md`.

Building the bootloader-linked hex, the `.hex` asset the in-app updater REQUIRES, and publishing.

---

### Packaging Release Artifacts

The version string comes from `FIRMWARE_REVISION` in `firmware/src/version.h`.

### 1. Build the production hex **bootloader-linked** (required for customer devices)

The release hex MUST be built with the **bootloader linker script**
`old_hv2_bootld.ld` (MPLAB X Project Properties → include `old_hv2_bootld.ld`,
exclude `p32MZ2048EFM144.ld`), **not** the default standalone build. The
bootloader-linked layout places the application at `0x9D000480` (leaving
`0x9D000000`–`0x9D000480` for the bootloader); the standalone build links the
app at `0x9D000000` and will **clobber the bootloader** if flashed on a customer
device. The standalone hex is for direct PICkit bench flashing only — never ship it.

Verify the candidate hex before publishing: lowest physical address `0x1D000000`,
exactly **408 bytes** in `[0x1D000000, 0x1D000480)` (the `.reset` vector), and the
bulk of code from `0x1D000480`. This matches every shipped release (v3.4.4 / v3.4.6b1 /
v3.5.0 are all identical in shape — only the top address grows with code size). The
`kseg0_program_mem` origin in the `.map` must read `0x9d000480`.

Then prove the hex through the bootloader, the route a customer's update takes. Program the bootloader built by `tools/release/build_bootloader.sh` (`bootloader/out/usb_bootloader-<sha>.hex`, v2.0), **not** the hex tracked under `usb_bootloader.X/dist/`, which is a stale v1.4 build (#1391; see `docs/BUILD_AND_TOOLCHAIN.md`). Confirm that the proof log reads `bootloader version = 2.0`.

### 2. Attach a raw **`.hex`** asset — REQUIRED for the in-app updater

The DAQiFi app's (`daqifi-app`) in-app firmware update (`daqifi-core`
`Firmware/GitHubFirmwareDownloadService.cs`) queries
`api.github.com/repos/daqifi/daqifi-nyquist-firmware/releases`, takes the
**highest version** that is not a draft, and selects the main-firmware asset by
**`name.EndsWith(".hex")`**. **A prerelease counts too:** `daqifi-app` asks for the latest
release with `includePreRelease: true`, so a prerelease with a `.hex` is offered to customers.
To keep a build away from them, leave it a draft or attach no `.hex`; `cut_release.sh`'s pre-release command attaches no `.hex` unless the cut is run with `--prerelease-offered-to-customers` (#1742). A release with **no `.hex` asset is skipped entirely** —
the app keeps offering the previous release. The `.zip` is **ignored** by the main-
firmware updater (zip is only consumed for the *WiFi* firmware path,
`wifi-firmware-<tag>.zip`). The manual flash dialog likewise filters `*.hex`.

So every full release that should be flashable in-app MUST attach a raw `.hex`
(any name ending `.hex`; the proven shape is v3.4.4's `DAQiFi_Nyquist.hex`).

Attach the `daqifi-nyquist-firmware-<VERSION>.hex` that `tools/release/cut_release.sh`
writes at the repo root: the bootloader-linked build it has just verified, and the one
step 1's bootloader proof must use. **Never attach or copy the hex in
`firmware/daqifi.X/dist/`**: it is whatever was built last, usually the standalone bench
layout, which must never ship.

### 3. Also zip it (archival / manual distribution)

`cut_release.sh` writes `daqifi-nyquist-firmware-<VERSION>.zip` beside the `.hex`, holding
that same `.hex`. Example: `daqifi-nyquist-firmware-3.5.0.zip`. Do not zip by hand.

### 4. Publish with both assets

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
Run it from a clean checkout of the release commit (`docs/RELEASING.md` step 4: never re-cut from a `main` that has moved past it). Publish only if `--verify-publish` prints `OK`. It writes `main`'s copy of the notes (the final merged text, from the published repository, not `origin`) to `.cut_release-notes-v<VERSION>.md` in the checkout, writes the release title (the notes' first `# ` heading) to `.cut_release-title-v<VERSION>.txt`, and checks the notes' header lines (no template text left on **Release date** or **Status**), the `.hex` and `.zip` against them, and that no `v<VERSION>` release or foreign `v<VERSION>` tag exists. See `docs/RELEASING.md` step 5.

`<RELEASE_COMMIT>` is the **full SHA** of the commit the `.hex` was cut from, the **Release commit** line of the notes. Never a branch name: `main` (or a release branch) moves, and a tag on a later commit sits on source that does not rebuild to the attached `.hex`. The tag is created explicitly through GitHub's refs API, which refuses an existing ref, and the release is created only if that succeeded; GitHub ignores `--target` for an existing tag, so `--target` alone cannot guarantee this. `cut_release.sh` prints these commands with the SHA filled in.
`cut_release.sh` builds with `DAQIFI_BUILD_KIND=1`, so its image reports `identity.build` `"release"` in `CONF:CAP:JSON?` (#1767). A rebuild of the tag without that macro, in MPLAB X or with `make`, says `"development"`, so its `.hex` and `firmware_crc32` differ from the release asset's.
Once a cut has started compiling, it clears `firmware/daqifi.X/build/` on every exit (and `dist/` too on success), so no object built with that macro reaches the next bench build. On every exit it also removes `DAQIFI_BUILD_KIND=1` from the generated makefiles, with `--keep-bootloader-makefiles` too, so a later build from them says `"development"`. A cut counts as complete only when its last line has run; any other exit (an error, a SIGTERM or SIGHUP, a closed output pipe) is a failed cut, whatever its exit status. On a SIGTERM, SIGHUP or SIGINT the cut first waits for the step running at that moment (the build, say) to end, so cleanup never races a compiler that is still writing `build/` or `dist/`. Once cleanup has started, a further SIGTERM, SIGHUP or SIGINT is ignored until it has finished. (A `kill -9` runs no cleanup at all, and leaves a running build orphaned.) When a cut fails after compiling, `dist/` and any asset it had already placed in the repo root (even one placed in the instant the signal arrived; a file of the same name that was there before the cut is never touched) are moved to a `.FAILED` folder beside the kept build log (the cut prints its path), with each `.hex` renamed `*.FAILED-unverified.hex`: that image says `"release"` and is not trusted, whether or not it had passed verification before the failure, so it is kept as evidence but out of reach of `flash.sh` and a publish step. If any of this cannot be done (a Windows process holding a file), the cut prints an ERROR naming what is left and exits nonzero (3 if the cut itself had completed); fix what it names before the next bench build.
After a cut, `Makefile-default.mk` and `Makefile-Nq3.mk` can hash differently from before it, even though `configurations.xml` is unchanged. That is MPLAB's generator, not the cut: in a tree that has been built it adds a dependency-checking block and renames the `.generated_files/flags` stamps. Every compile command stays the same, and a bench build after a trial cut was byte-identical to one from a tree that was never cut (2026-12-28).
The updater deterministically picks the `.hex`; the `.zip` stays for archival/manual use.

**Verify before declaring the release done:** `gh api repos/daqifi/daqifi-nyquist-firmware/releases`
→ confirm the new tag is the highest version among the non-draft releases (prereleases included) that **have a `.hex` asset**.
Otherwise the in-app updater will silently keep offering the prior version.

### Test and diagnostic hooks: what a release contains (#1486)

Test and diagnostic commands **ship in release images** when they are harmless,
because they help diagnose boards in the field. A hook that turns out to be
harmful can be left out of an image without deleting its code.

**Every hook is ON today, in every configuration, release included.** No
configuration sets any of the switches below.

| Switch (`firmware/src/Util/TestHooks.h`) | Commands it removes |
|---|---|
| `DAQIFI_TEST_HOOKS` | all of the families below that are not set on their own |
| `DAQIFI_HOOK_TEST_PATTERN` | `SYSTem:STReam:TEST:PATtern` and its query |
| `DAQIFI_HOOK_STREAM_BENCHMARK` | `SYSTem:STReam:BENCHmark` and its query |
| `DAQIFI_HOOK_DIO_PROBE` | `SYSTem:DIOProbe:*`, the probe table and its streaming hot-path calls |
| `DAQIFI_HOOK_FORCE_5V5` | `SYSTem:FORce5V5POWer:STATe` |
| `DAQIFI_HOOK_BQ_DPDM` | `SYSTem:POWer:BQ:DPDM` |
| `DAQIFI_HOOK_BQ_ILIM` | `SYSTem:POWer:BQ:ILIM` |
| `DAQIFI_HOOK_WINC_FAULT` | `SYSTem:DIAGnostic:WINC:FAULT` (#1592) |

- **Values.** 1 (in the image, the default) or 0 (left out). Anything else does
  not compile. A removed command answers `-113`, like any unregistered one, and
  with the test pattern off `CONF:CAP:JSON?` reports `"test_patterns":[]`.
- **To leave one out of a release**, set it to 0 in the compiler's preprocessor
  macros for that configuration (or in `TestHooks.h`), and build clean. Then run
  `test_1486_hooks_off.py <port> --expect-hooks-off` from the test suite on the
  image. It expects ALL seven families gone; with fewer off it names the ones
  still present.
- **What stays.** The test-pattern and benchmark *setters* in `streaming.c` stay
  in every image: `SYSTem:STReam:THRoughput` and the WiFi rate finder use them.
- **In code**, test a switch only as `#if HOOK_X()`. `#if HOOK_X` in a file that
  forgot the include is silently off; the function form does not compile there.
  `tools/lint/test_hook_switch.py` (CI) refuses every other form.

#### Classification

From a source-level census of the whole command table. Nothing in it was
measured on a board. A hook is **harmful** if triggering it by mistake could
lose or corrupt user data, change persisted settings, or leave the device in a
state a reset does not clear. No hook changes persisted settings.

Every command below except `THRoughput` is refused (`-221`) while a streaming
session is live, by the mid-stream gate (`SCPI_DispatchEnter`, #1353);
`THRoughput` has its own refusal. So the harm left is to the *next* session, to
the USB link, or to what is wired to the board.

| Hook | Class | Why |
|---|---|---|
| `STReam:TEST:PATtern` | harmful | Stays set until `0` or a reboot, and later sessions record synthetic values that nothing marks. |
| `STReam:BENCHmark` | harmful at level 2 | Level 2 replaces ADC values for as long as it is on. Leaving it clears the pattern it forced (#1504). |
| `DIOProbe:*` | harmful | Drives a header pin as an output even if the user configured it as an input: possible contention with whatever is wired there. |
| `FORce5V5POWer:STATe` | harmful (inferred) | Switches the 5/10 V rail, which the analog front end and the DAC outputs depend on. |
| `POWer:BQ:DPDM` | harmful | Can drop USB until the cable is replugged. |
| `POWer:BQ:ILIM` | harmful (inferred) | A low limit may brown out the board, and it stops the automatic input-current limit until a reboot. |
| `WIFI:IPERF:*` | harmless | Loads the radio. Stopping a run resets the WiFi module. |
| `STORage:SD:FAILNext` | harmful by design, gated | Injects an SD fault: USB only, one-shot, cleared at boot, logged. |
| `DIAGnostic:WINC:FAULT` | harmful by design, gated | Injects WiFi-module faults. Kinds 1 and 2 hit the TX-buffer handshake (#1592): kind 2 leaks buffers until the zero-grant backstop resets the module, so WiFi is down ~20 s. Kind 3 fails the next n module inits (#1602), so WiFi is down until the firmware's reset-and-retry brings it back, at most ~62 s of backoff from a fresh episode (a re-arm while one is still open continues its backoff, up to 60 s per failure). USB only (refused over TCP), at most 1000 injections per arm (5 for kind 3), and logged on every arm and disarm. Kinds 1 and 2 end at any WiFi-module re-initialisation; kind 3 is used up by re-initialisations, one per init. A reboot ends all three. |
| `STORage:SD:BENCHmark` | harmless | Writes its own scratch file; overwrites no user file. |
| `STReam:THRoughput` | harmless | Bounded synthetic run; restores the settings it changes. Clears the previous session's statistics. |
| `LOG:TEST` | harmless | Adds log entries. Its crash branch is a separate compile-time switch (`CRASH_RECORD_TEST_HOOK`) that is never defined in a shipped build. |
| `POWer:BQ:FAULT:CLEar` | harmless | Clears diagnostic fault latches. |
| `DIAGnostic:SPIBus:MISOFight?`, `CROSScs?` | harmless | Needs WiFi off, no stream and an idle SD card. |

The six families classed harmful without a gate of their own are the six with a
switch. Whether any of them should be off in a release, or get a stronger
runtime gate instead, is not decided yet (#1486 step 2).

The seventh switch, `DAQIFI_HOOK_WINC_FAULT`, guards a hook that is harmful
but gated. **It ships in release images for now, on the strength of that
runtime gate** (operator decision for #1592, 2026-12-21). The operator's
direction is that hooks like this belong in development builds only, so this
default is to be revisited with the rest under #1486 step 2.
