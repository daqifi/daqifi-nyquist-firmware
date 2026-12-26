#!/usr/bin/env python3
"""Self-test for cut_release.sh's pre-release publish command (#1742).

The in-app updater offers the highest-versioned non-draft release that has a
.hex asset, PRE-RELEASES INCLUDED: daqifi-app calls
GetLatestReleaseAsync(includePreRelease: true), and Daqifi.Core 2.4.0's
FindLatestRelease drops any release without an asset ending ".hex" before it
compares versions. cut_release.sh used to print a pre-release command that
attached the .hex while calling it "kept OUT of the customer update path".

What this checks, with no build and no network:

  1. By default the printed pre-release command (b) attaches the .zip and NOT
     the .hex, and says the updater does not offer it. It offers no other
     route to customers (no hex upload afterwards): that choice is made at
     the cut, with the option, on a new version.
  2. With --prerelease-offered-to-customers, (b) attaches the .hex too, and its
     heading says in plain words that customers will be offered the firmware.
  3. The full-release command (a) is unchanged: .hex + .zip, --latest.
  4. The false claims are gone: no "kept OUT of the customer update path", no
     "NON-prerelease" rule, and the step-2 query no longer drops pre-releases.
  5. The option is refused with --verify-publish (in either order), accepted by
     the cut's parser, and an unknown option is still refused.

Runs the REAL block: the hand-off text is extracted from cut_release.sh
between its >>>BEGIN/<<<END markers and executed by bash, so editing the block
into uselessness, or removing its markers, fails this test. Every run puts a
fake `gh`, `powershell.exe` and `ipecmd.exe` first on PATH that log the call
and fail, and the test fails if any of them was called: the hand-off must only
print, and the option checks must stop before anything remote.

Run:  python3 tools/release/selftest_cut_release_prerelease.py
"""
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
CUT = os.path.join(HERE, "cut_release.sh")
BEGIN = ">>>BEGIN #1742 publish hand-off"
END = "<<<END #1742 publish hand-off"
OPTION = "--prerelease-offered-to-customers"

VER = "9.9.9"
SHA = "a" * 40
ASSET_HEX = "daqifi-nyquist-firmware-%s.hex" % VER
ASSET_ZIP = "daqifi-nyquist-firmware-%s.zip" % VER

FAILS = []


def check(ok, what):
    print("  [%s] %s" % ("PASS" if ok else "FAIL", what))
    if not ok:
        FAILS.append(what)


def extract_block():
    with open(CUT, encoding="utf-8") as f:
        text = f.read()
    m = re.search(r"^# %s\n(.*?)^# %s\n" % (re.escape(BEGIN), re.escape(END)),
                  text, re.S | re.M)
    if not m:
        print("FATAL: the %r ... %r markers are missing from cut_release.sh"
              % (BEGIN, END))
        sys.exit(1)
    return text, m.group(1)


def fake_bin(tmp):
    """A PATH directory whose remote-facing tools log the call and fail."""
    d = os.path.join(tmp, "bin")
    os.makedirs(d)
    log = os.path.join(tmp, "calls.log")
    for name in ("gh", "powershell.exe", "ipecmd.exe"):
        p = os.path.join(d, name)
        with open(p, "w") as f:
            f.write('#!/bin/sh\necho "%s $*" >> "%s"\nexit 97\n' % (name, log))
        os.chmod(p, os.stat(p).st_mode | stat.S_IEXEC)
    return d, log


def calls(log):
    if not os.path.exists(log):
        return ""
    with open(log) as f:
        return f.read()


def run_block(block, pre_hex, tmp):
    bindir, log = fake_bin(os.path.join(tmp, "hex%d" % pre_hex))
    env = dict(os.environ,
               PATH=bindir + os.pathsep + os.environ["PATH"],
               VER=VER, SRC_SHA=SHA, ASSET_HEX=ASSET_HEX, ASSET_ZIP=ASSET_ZIP,
               ASSET_CUT="daqifi-nyquist-firmware-%s.cut" % VER,
               REPO_SLUG="daqifi/daqifi-nyquist-firmware",
               GH_REPO="github.com/daqifi/daqifi-nyquist-firmware",
               NOTES_LOCAL=".cut_release-notes-v%s.md" % VER,
               TITLE_LOCAL=".cut_release-title-v%s.txt" % VER,
               PRE_HEX=str(pre_hex))
    r = subprocess.run(["bash", "-euo", "pipefail", "-c", block], env=env,
                       capture_output=True, text=True, timeout=60)
    return r, calls(log)


def section(out, start, stop):
    """The text from the line containing `start` up to the one with `stop`."""
    i = out.find(start)
    j = out.find(stop, i + 1) if i >= 0 else -1
    return out[i:j] if i >= 0 and j > i else ""


def release_create(sec):
    """The `gh release create ...` command of one section, joined."""
    i = sec.find("gh release create")
    if i < 0:
        return ""
    j = sec.find("&& t=", i)
    return sec[i:j if j > i else len(sec)]


def run_cut(args, tmp, label):
    bindir, log = fake_bin(os.path.join(tmp, label))
    env = dict(os.environ, PATH=bindir + os.pathsep + os.environ["PATH"])
    for v in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE"):
        env.pop(v, None)
    r = subprocess.run(["bash", CUT] + args, env=env, capture_output=True,
                       text=True, timeout=120)
    return r, calls(log)


def main():
    print("selftest_cut_release_prerelease -- the pre-release command (#1742)")
    text, block = extract_block()
    tmp = tempfile.mkdtemp(prefix="cutrel1742-")
    try:
        # 1. Default: (b) attaches the .zip only.
        r, log = run_block(block, 0, tmp)
        check(r.returncode == 0, "default: the hand-off block runs (rc %d, %r)"
              % (r.returncode, r.stderr[-200:]))
        check(log == "", "default: the hand-off calls no remote tool (%r)" % log)
        out = r.stdout
        a = section(out, "(a) FULL release", "(b) PRE-RELEASE")
        b = section(out, "(b) PRE-RELEASE", "The last step re-reads")
        cb = release_create(b)
        check("--prerelease" in cb and ASSET_ZIP in cb,
              "default: (b) is a pre-release carrying the .zip")
        check(ASSET_HEX not in cb,
              "default: (b) does NOT attach the .hex, so the updater never offers it")
        check("NO .hex" in b and "does\n         NOT offer it" in b,
              "default: (b)'s heading says no .hex, not offered")
        check(OPTION in b, "default: (b) names the option that would offer it")
        # Reaching customers is chosen at the cut, with the option, on a new
        # version: the default text offers no other route (no upload of the
        # hex afterwards, no "cut again", which the asset preflight refuses).
        check("gh release upload" not in b and "cut again" not in b
              and "bump the version" in b,
              "default: (b) offers no upload route; to reach customers, bump "
              "the version and cut with the option")
        ca = release_create(a)
        check(ASSET_HEX in ca and ASSET_ZIP in ca and "--latest" in ca
              and "--prerelease" not in ca,
              "(a) is unchanged: .hex + .zip, --latest, not a pre-release")

        # 2. With the option: (b) attaches the .hex and says so plainly.
        r, log = run_block(block, 1, tmp)
        check(r.returncode == 0, "option: the hand-off block runs (rc %d)"
              % r.returncode)
        check(log == "", "option: the hand-off calls no remote tool (%r)" % log)
        b = section(r.stdout, "(b) PRE-RELEASE", "The last step re-reads")
        cb = release_create(b)
        check(ASSET_HEX in cb and ASSET_ZIP in cb and "--prerelease" in cb,
              "option: (b) attaches the .hex and the .zip")
        check("CUSTOMERS WILL BE OFFERED THIS FIRMWARE" in b
              and "v%s" % VER in b,
              "option: (b)'s heading says customers will be offered v%s" % VER)

        # 3/4. The false claims and the filter are gone from the script.
        check("kept OUT of the customer update path" not in text,
              "the 'kept OUT of the customer update path' claim is gone")
        check("NON-prerelease" not in text,
              "the 'newest non-draft, NON-prerelease' rule is gone")
        check("flags decide" not in text,
              "the 'flags decide who gets the build' claim is gone")
        step2 = section(out, "2. Verify what the in-app updater will offer",
                        "The working tree")
        check("select(.draft==false)" in step2
              and ".prerelease==false" not in step2
              and "prerelease=" in step2,
              "step 2 lists pre-releases too, with their prerelease flag")
        check("head" not in step2.split("--jq")[1].split("After (a)")[0],
              "step 2 lists every release: no head truncates the hex=true line")

        # The block above is fed PRE_HEX by hand, so prove the script's own
        # value reaches it: (i) the real argument parser leaves PRE_HEX 0 by
        # default (other options too) and sets 1 only for the option; (ii) the
        # name appears on exactly the four known lines, so nothing between the
        # parser and the block can change it.
        parser = text[text.index("KEEP_BL_MK=0\n"):
                      text.index("# --- locate repo root")]
        def parsed(args):
            r = subprocess.run(["bash", "-c", parser + 'echo "PRE_HEX=$PRE_HEX"',
                                "x"] + args, capture_output=True, text=True,
                               timeout=30)
            return r.stdout.strip().splitlines()[-1:] or [r.stderr]
        check(parsed([]) == ["PRE_HEX=0"]
              and parsed(["--keep-bootloader-makefiles", "--version", "1.2.3"])
              == ["PRE_HEX=0"]
              and parsed([OPTION]) == ["PRE_HEX=1"],
              "the real parser: PRE_HEX is 0 by default and with other "
              "options, 1 only with %s" % OPTION)
        uses = sorted(l.strip() for l in text.splitlines()
                      if re.search(r"\bPRE_HEX\b", l))
        check(uses == sorted([
            'PRE_HEX=0',
            '--prerelease-offered-to-customers) PRE_HEX=1; shift ;;',
            'if [ "$VERIFY_MODE" -eq 1 ] && [ "$PRE_HEX" -eq 1 ]; then',
            'if [ "$PRE_HEX" -eq 1 ]; then']),
              "PRE_HEX is set only by its default and the option, and read "
              "only by the refusal and the hand-off (got %r). If a CORRECT "
              "change added a line, do not just accept it: first check that "
              "PRE_HEX still cannot become 1 without %s (the parser leg above "
              "covers the parser only, not a later assignment), then add that "
              "exact line to this list" % (uses, OPTION))

        # 5. Option parsing against the real script.
        r, log = run_cut(["--verify-publish", SHA, OPTION], tmp, "vp1")
        check(r.returncode == 2 and OPTION in r.stderr and log == "",
              "%s after --verify-publish is refused, exit 2, nothing called "
              "(rc %d, %r, calls %r)" % (OPTION, r.returncode, r.stderr[-160:], log))
        r, log = run_cut([OPTION, "--verify-publish", SHA], tmp, "vp2")
        check(r.returncode == 2 and OPTION in r.stderr and log == "",
              "%s before --verify-publish is refused too (rc %d)"
              % (OPTION, r.returncode))
        # Accepted by the cut's parser: with a --version that cannot match,
        # the script must get past argument parsing and stop at the version
        # check (exit 1), before any build or remote call.
        r, log = run_cut([OPTION, "--version", "0.0.0-selftest"], tmp, "cut")
        check(r.returncode == 1 and "unknown arg" not in r.stderr
              and "--version was '0.0.0-selftest'" in r.stderr and log == "",
              "the cut accepts %s and stops at the version check, nothing "
              "called (rc %d, %r, calls %r)"
              % (OPTION, r.returncode, r.stderr[-160:], log))
        r, log = run_cut(["--prerelease-offered"], tmp, "unk")
        check(r.returncode == 2 and "unknown arg" in r.stderr,
              "a shortened option is still an unknown arg (rc %d)" % r.returncode)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print()
    if FAILS:
        print("FAIL: %d check(s) failed" % len(FAILS))
        return 1
    print("PASS: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
