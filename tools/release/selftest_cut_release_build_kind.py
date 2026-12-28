#!/usr/bin/env python3
"""Self-test for cut_release.sh's #1767 build-kind helpers.

Runs the REAL helpers: the block between `# >>>BEGIN #1767 build-kind helpers`
and `# <<<END #1767 build-kind helpers` is extracted from cut_release.sh and run
under bash, as selftest_release_hex_layout.py does for the hex validator.

  add_build_kind_macro        the macro lands on the line, also when the macro
                              list ends in DAQIFI_TEST_HOOKS=0; refuses a file
                              that already names it.
  strip_build_kind_makefiles  removes -DDAQIFI_BUILD_KIND=1 from every
                              makefile and FAILS if any spelling is left.
  quarantine_failed           moves a failed cut's dist/ and assets aside and
                              renames each .hex *.FAILED-unverified.hex.

It also checks that cleanup() uses them: the strip runs whatever
--keep-bootloader-makefiles says, the quarantine runs on a failed exit, and
put_asset records what it placed.

Usage: python3 tools/release/selftest_cut_release_build_kind.py
"""
import io, os, re, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
CUT = os.path.join(HERE, "cut_release.sh")
CFG = os.path.join(HERE, "..", "..", "firmware", "daqifi.X", "nbproject",
                   "configurations.xml")
fails = 0


def ck(label, cond, detail=""):
    global fails
    print("  %s %s" % ("PASS" if cond else "FAIL", label))
    if not cond:
        fails += 1
        if detail:
            print("       " + detail.rstrip().replace("\n", "\n       "))


def source():
    return io.open(CUT, encoding="utf-8", errors="replace").read().replace("\r\n", "\n")


def helpers(src):
    m = re.search(r"# >>>BEGIN #1767 build-kind helpers\n(.*?)# <<<END #1767 build-kind helpers",
                  src, re.S)
    return m.group(1) if m else None


def sh(block, script, cwd):
    p = subprocess.run(["bash", "-c", "set -u\n" + block + "\n" + script],
                       cwd=cwd, capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def main():
    src = source()
    block = helpers(src)
    ck("cut_release.sh carries the #1767 build-kind helpers block", block is not None)
    if block is None:
        return 1
    tmp = tempfile.mkdtemp(prefix="selftest_build_kind_")
    try:
        # ---- add_build_kind_macro (B) ----
        real = [l for l in read(CFG).replace("\r\n", "\n").split("\n")
                if "FORCE_BOOTLOADER_FLAG_VALUE=" in l][0]
        for name, line in (
                ("the committed macro line", real),
                ("a macro list ending in DAQIFI_TEST_HOOKS=0 (docs/RELEASE_PROCESS.md)",
                 real.replace('"/>', ';DAQIFI_TEST_HOOKS=0"/>'))):
            write(os.path.join(tmp, "in.xml"), "<a>\n" + line + "\n</a>\n")
            rc, out = sh(block, "add_build_kind_macro in.xml out.xml 2", tmp)
            got = read(os.path.join(tmp, "out.xml")).split("\n")[1] if rc == 0 else ""
            ck("macro added: " + name, rc == 0 and got.endswith(';DAQIFI_BUILD_KIND=1"/>')
               and got.count("DAQIFI_BUILD_KIND") == 1, out + got)
        write(os.path.join(tmp, "in.xml"), "<a>\n" + real.replace('"/>', ';DAQIFI_BUILD_KIND=0"/>') + "\n</a>\n")
        rc, out = sh(block, "add_build_kind_macro in.xml out.xml 2", tmp)
        ck("a file that already names DAQIFI_BUILD_KIND is refused", rc != 0, out)
        write(os.path.join(tmp, "in.xml"), "<a>\n<x/>\n</a>\n")
        rc, out = sh(block, "add_build_kind_macro in.xml out.xml 2", tmp)
        ck("a line with no value attribute is refused", rc != 0, out)

        # ---- strip_build_kind_makefiles (A) ----
        nb = os.path.join(tmp, "nb")
        dflt = ('\t${MP_CC} -DXPRJ_default=$(CND_CONF) -DFORCE_BOOTLOADER_FLAG_VALUE="0xF4CEB007" '
                '-DDAQIFI_BUILD_KIND=1 -MP x.c\n'
                '\t${MP_CC} -DFORCE_BOOTLOADER_FLAG_VALUE="0xF4CEB007" -DDAQIFI_BUILD_KIND=1\n')
        write(os.path.join(nb, "Makefile-default.mk"), dflt)
        write(os.path.join(nb, "Makefile-Nq3.mk"), "\t${MP_CC} -DXPRJ_Nq3 x.c\n")
        rc, out = sh(block, "strip_build_kind_makefiles nb", tmp)
        d = read(os.path.join(nb, "Makefile-default.mk"))
        ck("the macro is stripped, mid-line and at the end of a line",
           rc == 0 and "DAQIFI_BUILD_KIND" not in d
           and d.count('-DFORCE_BOOTLOADER_FLAG_VALUE="0xF4CEB007"') == 2 and " -MP x.c" in d, out + d)
        ck("...and a makefile without it is left byte-identical",
           read(os.path.join(nb, "Makefile-Nq3.mk")) == "\t${MP_CC} -DXPRJ_Nq3 x.c\n")
        for name, text in (("a quoted spelling", '\t${MP_CC} -D"DAQIFI_BUILD_KIND=1" x.c\n'),
                           ("another value", "\t${MP_CC} -DDAQIFI_BUILD_KIND=10 x.c\n")):
            write(os.path.join(nb, "Makefile-default.mk"), text)
            rc, out = sh(block, "strip_build_kind_makefiles nb", tmp)
            ck("strip FAILS when %s is left" % name,
               rc != 0 and "DAQIFI_BUILD_KIND" in read(os.path.join(nb, "Makefile-default.mk")), out)

        # ---- quarantine_failed (E) ----
        dist = os.path.join(tmp, "repo", "dist", "default", "production")
        write(os.path.join(dist, "daqifi.X.production.hex"), ":00000001FF\n")
        write(os.path.join(dist, "daqifi.X.production.map"), "map\n")
        write(os.path.join(tmp, "repo", "daqifi-nyquist-firmware-9.9.9.hex"), ":00000001FF\n")
        rc, out = sh(block, "quarantine_failed q repo/dist repo/daqifi-nyquist-firmware-9.9.9.hex", tmp)
        q = os.path.join(tmp, "q")
        hexes = sorted(os.path.relpath(os.path.join(r, n), q) for r, _d, ns in os.walk(q)
                       for n in ns if n.endswith(".hex")) if os.path.isdir(q) else []
        ck("dist/ and the asset are moved out, each .hex renamed FAILED",
           rc == 0 and not os.path.exists(os.path.join(tmp, "repo", "dist"))
           and not os.path.exists(os.path.join(tmp, "repo", "daqifi-nyquist-firmware-9.9.9.hex"))
           and hexes == ["daqifi-nyquist-firmware-9.9.9.FAILED-unverified.hex",
                         "dist/default/production/daqifi.X.production.FAILED-unverified.hex"]
           and os.path.isfile(os.path.join(q, "dist", "default", "production", "daqifi.X.production.map")),
           out + repr(hexes))
        rc, out = sh(block, "quarantine_failed q2 repo/nothing", tmp)
        ck("nothing to move: success, and no directory made",
           rc == 0 and not os.path.exists(os.path.join(tmp, "q2")), out)

        # ---- cleanup() wiring ----
        m = re.search(r"\ncleanup\(\) \{\n(.*?)\n\}\ntrap cleanup EXIT", src, re.S)
        body = m.group(1) if m else ""
        keep = re.search(r'if \[ "\$KEEP_BL_MK" -eq 0 \]; then\n(.*?)\n  fi\n', body, re.S)
        ck("cleanup() strips the makefiles outside the --keep-bootloader-makefiles branch",
           "strip_build_kind_makefiles" in body and keep is not None
           and "strip_build_kind_makefiles" not in keep.group(0))
        # Under set -e a bare failing rm ends the trap before the FATAL / exit 3
        # block; each must carry its own handler (`|| ...` or `if ... ! rm`).
        bare_rm = []
        for ln in body.split("\n"):
            t = ln.strip()
            if t.startswith("#") or not re.search(r'(^|[\s;|&])rm -', t):
                continue
            if "! rm -" in t or (re.search(r'rm -[^|]*\|\|', t + " ") is not None) or t.endswith("\\"):
                continue
            bare_rm.append(t)
        ck("every rm in cleanup() has its own failure handler", bool(body) and not bare_rm, repr(bare_rm))
        ck("...unconditionally: the call is the whole if-condition, at the trap's top level",
           re.search(r'\n  if strip_build_kind_makefiles "\$REPO/\$PRJ/nbproject"; then\n', body) is not None)
        ck("cleanup() quarantines dist/ and the placed assets on a failed exit",
           re.search(r'elif quarantine_failed "\$FAILED_DIR" "\$REPO/\$PRJ/dist" '
                     r'\$\{ASSETS_MADE\[@\]\+"\$\{ASSETS_MADE\[@\]\}"\}', body) is not None)
        ck("cleanup() exits nonzero when the tree could not be restored",
           re.search(r'\[ "\$rc" -ne 0 \] \|\| exit 3', body) is not None)
        ck("put_asset records each asset it placed",
           re.search(r'put_asset\(\) \{[^}]*ASSETS_MADE\+=\("\$PWD/\$2"\)', src) is not None)
        ck("the flip uses add_build_kind_macro",
           re.search(r'add_build_kind_macro "\$FLIPPED_EX" "\$FLIPPED_CFG" "\$MCLN"', src) is not None)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("\n===== selftest_cut_release_build_kind: %s =====" % ("PASS" if not fails else "%d FAIL" % fails))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
