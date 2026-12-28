#!/usr/bin/env python3
"""Self-test for the release-hex layout validator inside cut_release.sh.

Runs the REAL validator rather than a copy: the python block is extracted from
cut_release.sh between its heredoc markers and executed. A duplicated copy
would drift from the shipping check, and this repo has been bitten by exactly
that before (a from-scratch check_release_hex.py that re-implemented checks
cut_release.sh already made).

Cases, all synthetic Intel-HEX:
  1 a well-formed BOOTLOADER-LINKED image                 -> pass
  2 the same image plus one boot-flash record @0x1FC00000 -> FAIL (#764)
  3 a STANDALONE image (bulk at 0x1D000000)               -> fail
  4 a truncated reset vector (407 bytes)                  -> fail
  5 a record at 0x1D100000, i.e. the UPPER panel          -> FAIL (#909)
  6 a record ending exactly at 0x1D100000                 -> pass (#909 boundary)
  7 a bench build: "build":"development", no release text -> fail (#1767)
  8 a duplicate, overlapping or zero-length data record   -> fail (#1767)
Every image except 7 and the deliberately broken text cases ("neither build text", the gap split)
carries the "build":"release", text a cut build holds.

Usage: python3 tools/release/selftest_release_hex_layout.py
"""
import io, os, re, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
CUT = os.path.join(HERE, "cut_release.sh")


def extract_validator():
    src = io.open(CUT, encoding="utf-8", errors="replace").read().replace("\r\n", "\n")
    m = re.search(r"python3 - \"\$HEX\" <<'PY'.*?\n(.*?)\nPY\n", src, re.S)
    if not m:
        raise SystemExit("FAIL: could not locate the validator heredoc in cut_release.sh")
    return m.group(1)


def hex_records(chunks):
    """chunks: list of (addr, nbytes) zero-filled, or (addr, bytes) for real
    data (#1767). Emits minimal Intel-HEX."""
    out = []
    cur_base = None
    for addr, n in chunks:
        payload_bytes = n if isinstance(n, bytes) else bytes(n)
        n = len(payload_bytes)
        base = addr >> 16
        if base != cur_base:
            payload = "%04X" % base
            b = 2 + 0 + 4 + int(payload[0:2], 16) + int(payload[2:4], 16)
            out.append(":02000004%s%02X" % (payload, ((~b + 1) & 0xFF)))
            cur_base = base
        off = addr & 0xFFFF
        if n == 0:   # b"": one zero-length data record (#1767)
            out.append(":00%04X00%02X" % (off, (~(((off >> 8) & 0xFF) + (off & 0xFF)) + 1) & 0xFF))
        while n > 0:
            take = min(n, 16)
            chunk = payload_bytes[len(payload_bytes) - n:][:take]
            data = chunk.hex().upper()
            s = take + ((off >> 8) & 0xFF) + (off & 0xFF) + 0 + 0 + sum(chunk)
            out.append(":%02X%04X00%s%02X" % (take, off, data, ((~s + 1) & 0xFF)))
            off += take
            n -= take
    out.append(":00000001FF")
    return "\n".join(out) + "\n"


def run(validator, chunks):
    with tempfile.NamedTemporaryFile("w", suffix=".hex", delete=False) as f:
        f.write(hex_records(chunks))
        path = f.name
    try:
        p = subprocess.run([sys.executable, "-c", validator, path],
                           capture_output=True, text=True)
        # Return BOTH streams. If the extracted validator raises, the traceback
        # goes to stderr -- dropping it leaves a failing test with nothing to
        # debug from, which is the failure mode this self-test exists to catch.
        return p.returncode, (p.stdout or '') + (p.stderr or '')
    finally:
        os.unlink(path)


# #1767: the text a cut build's image holds (SCPIInterface.c emits it as one literal).
# The split cases below cut it at byte 30, inside "build":"release", (bytes 25-42).
BUILD_TEXT = b'"firmware_crc32":"%08lX","build":"release",'
GOOD = [(0x1D000000, 408), (0x1D000480, 256), (0x1D000580, BUILD_TEXT)]
DEV = GOOD[:2] + [(0x1D000580, BUILD_TEXT.replace(b'release', b'development'))]
CASES = [
    ("bootloader-linked image",              GOOD,                                   0),
    ("boot-flash record present (#764)",     GOOD + [(0x1FC00000, 16)],              1),
    ("standalone image (bulk at base)",      [(0x1D000000, 256)] + GOOD[2:],         1),
    ("truncated reset vector (407 B)",       [(0x1D000000, 407)] + GOOD[1:],         1),
    # #909: the bootloader erases only the LOWER panel (0x1D000000-0x1D0FFFFF),
    # so anything at/above 0x1D100000 would be programmed into unerased flash.
    ("spills into upper panel (#909)",       GOOD + [(0x1D100000, 16)],              1),
    # Boundary, in the direction that must still PASS: a record whose LAST byte
    # is 0x1D0FFFFF ends exactly at 0x1D100000 and is entirely in the lower
    # panel. An off-by-one here would reject every maximally-packed image.
    ("fills lower panel exactly (#909)",     GOOD + [(0x1D0FFFF0, 16)],              0),
    # #1767: a build without DAQIFI_BUILD_KIND=1 says "development" -> refused.
    ("bench build, no release marker",       DEV,                                    1),
    ("neither build text",                   GOOD[:2],                               1),
    ("both build texts",                     GOOD + [(0x1D000600, DEV[2][1])],       1),
    # The text split by a 4-byte address gap must not match across it ...
    ("build text split by an address gap",   GOOD[:2] + [(0x1D000580, BUILD_TEXT[:30]),
                                              (0x1D0005A2, BUILD_TEXT[30:])],         1),
    # ... and contiguous records written out of order must still match.
    ("build text in out-of-order records",   GOOD[:2] + [(0x1D00059E, BUILD_TEXT[30:]),
                                              (0x1D000580, BUILD_TEXT[:30])],         0),
    # #1767 r2: a later, shorter record at the same address used to replace the
    # development text in what verification read, so this image passed. The
    # fixture writes 16-byte records; "build":"development", starts at byte 25
    # (0-based) of the text, in the record at 0x1D000610, so the duplicate goes there.
    ("development text under a duplicate",   GOOD + [(0x1D000600, DEV[2][1]),
                                              (0x1D000610, DEV[2][1][16:20])],        1),
    ("record overlapping the one before",    GOOD + [(0x1D000600, 16), (0x1D000608, 16)], 1),
    ("records that only touch",              GOOD + [(0x1D000600, 16), (0x1D000610, 16)], 0),
    # An empty record at 0x1D000610 used to replace the development text's
    # bytes there in what verification read, while programming nothing.
    ("development text under an empty record", GOOD + [(0x1D000600, DEV[2][1]), (0x1D000610, b"")], 1),
]

def main():
    validator = extract_validator()
    if "BOOT_FLASH_LO" not in validator:
        print("FAIL: the extracted validator has no boot-flash check (#764)")
        return 1
    if "UPPER_PANEL_LO" not in validator:
        print("FAIL: the extracted validator has no lower-panel containment check (#909)")
        return 1
    if '"build":"release",' not in validator:
        print("FAIL: the extracted validator has no build-marker check (#1767)")
        return 1
    failures = 0
    for name, chunks, want in CASES:
        rc, out = run(validator, chunks)
        ok = (rc == 0) if want == 0 else (rc != 0)
        print("  %-38s rc=%d want=%s -> %s" % (name, rc, "pass" if want == 0 else "fail",
                                               "PASS" if ok else "FAIL"))
        if not ok:
            failures += 1
            print(out.rstrip())
    print("\n===== selftest_release_hex_layout: %d PASS, %d FAIL ====="
          % (len(CASES) - failures, failures))
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
