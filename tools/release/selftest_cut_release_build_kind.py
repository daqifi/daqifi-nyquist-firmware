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
        if os.geteuid() != 0:   # root ignores the mode, so nothing could be locked
            locked = os.path.join(tmp, "repo", "locked")
            write(os.path.join(locked, "dist", "x.hex"), ":00000001FF\n")
            write(os.path.join(tmp, "repo", "daqifi-nyquist-firmware-9.9.8.hex"), ":00000001FF\n")
            os.chmod(locked, 0o555)
            rc, out = sh(block, "quarantine_failed q3 repo/locked/dist repo/daqifi-nyquist-firmware-9.9.8.hex", tmp)
            os.chmod(locked, 0o755)
            ck("a path that cannot be moved: the rest are still moved, and it fails",
               rc != 0 and os.path.isfile(os.path.join(tmp, "q3", "daqifi-nyquist-firmware-9.9.8.FAILED-unverified.hex")), out)
            write(os.path.join(nb, "Makefile-default.mk"), "\t${MP_CC} -DDAQIFI_BUILD_KIND=1 x.c\n")
            os.chmod(os.path.join(nb, "Makefile-default.mk"), 0)
            rc, out = sh(block, "strip_build_kind_makefiles nb", tmp)
            os.chmod(os.path.join(nb, "Makefile-default.mk"), 0o644)
            ck("strip FAILS when a makefile cannot be read", rc != 0, out)
            hidden = os.path.join(tmp, "repo", "dist4", "sub")
            write(os.path.join(hidden, "y.hex"), ":00000001FF\n")
            os.chmod(hidden, 0)
            rc, out = sh(block, "quarantine_failed q4 repo/dist4", tmp)
            for d in (hidden, os.path.join(tmp, "q4", "dist4", "sub")):
                if os.path.isdir(d):
                    os.chmod(d, 0o755)
            ck("a .hex the final search cannot reach: an ERROR, not silence",
               rc != 0 and "could not search" in out, out)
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
        # cleanup() runs with set +e, so a bare failing rm would go unreported
        # (and nothing would set RESTORE_FAILED); each must carry its own handler
        # (`|| ...` or `if ... ! rm`).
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
                     r'\$\{placed\[@\]\+"\$\{placed\[@\]\}"\}', body) is not None
           and re.search(r'\[ "\$a" -ef "\$ZIP_TMP/\$\{a##\*/\}\.part" \]', body) is not None)
        ck("cleanup() never infers success from the exit status",
           bool(body) and '"$rc" -eq 0' not in body and "CUT_COMPLETE" in body)
        last = [ln for ln in src.split("\n") if ln.strip()][-1]
        ck("CUT_COMPLETE=1 is the script's last line", last.startswith("CUT_COMPLETE=1"), last)

        # ---- cleanup() run for real (the function verbatim, Windows-only tools stubbed) ----
        fn = re.search(r"\ncleanup\(\) \{\n.*?\n\}\n", src, re.S)
        sig = re.search(r"\ntrap cleanup EXIT\n(?:#[^\n]*\n)*(trap 'exit 143' TERM;[^\n]*)\n", src)
        def run_cleanup(name, complete, pre="", pipe_closed=False, lock_dist=False, term_in_cleanup=False,
                        foreign_asset=False):
            r = os.path.join(tmp, "c_" + name)
            prod = os.path.join(r, "repo", "prj", "dist", "default", "production")
            write(os.path.join(prod, "daqifi.X.production.hex"), ":00000001FF\n")
            write(os.path.join(r, "repo", "prj", "nbproject", "configurations.xml"), "flipped\n")
            write(os.path.join(r, "repo", "prj", "nbproject", "Makefile-default.mk"), "\tcc -DDAQIFI_BUILD_KIND=1 x.c\n")
            write(os.path.join(r, "backup.xml"), "original\n")
            write(os.path.join(r, "build.log"), "log\n")
            zt = os.path.join(r, "repo", ".cut_release.T")
            write(os.path.join(zt, "asset.hex.part"), ":00000001FF\n")
            if foreign_asset:   # recorded, but not this run's file: a name ln refused
                write(os.path.join(r, "repo", "asset.hex"), "someone else's\n")
            else:
                os.link(os.path.join(zt, "asset.hex.part"), os.path.join(r, "repo", "asset.hex"))
            if lock_dist:
                os.chmod(prod, 0o555)
            script = "\n".join([
                "set -euo pipefail",
                block,
                "say() { printf '\\n=== %s ===\\n' \"$*\"; }",
                "powershell.exe() { %sreturn 0; }" % ("sleep 2; " if term_in_cleanup else ""),
                "wslpath() { echo x; }",
                'REPO="%s/repo" PRJ=prj CFG="%s/repo/prj/nbproject/configurations.xml"' % (r, r),
                'BACKUP_CFG="%s/backup.xml" BUILD_LOG="%s/build.log" FAILED_DIR="%s/build.FAILED"' % (r, r, r),
                'BUILD_STARTED=1 KEEP_BL_MK=0 ZIP_TMP="%s" PRJGEN_WIN=x ASSETS_MADE=("%s/repo/asset.hex")' % (zt, r),
                "CUT_COMPLETE=%d" % (1 if complete else 0),
                fn.group(0) if fn else "cleanup() { :; }",
                "trap cleanup EXIT",
                (sig.group(1) if sig else "true") if term_in_cleanup else "true",
                pre or "true", ""])
            path = os.path.join(r, "run.sh")
            write(path, script)
            cmd = ["bash", "-c", 'bash "$0" | head -c0; exit "${PIPESTATUS[0]}"', path] if pipe_closed \
                else ["bash", path]
            if term_in_cleanup:   # TERM lands while cleanup is regenerating (the slow stub)
                import signal, time
                pp = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                time.sleep(0.8)
                pp.send_signal(signal.SIGTERM)
                o, _ = pp.communicate()
                p = subprocess.CompletedProcess(cmd, pp.returncode, o, "")
            else:
                p = subprocess.run(cmd, capture_output=True, text=True)
            if lock_dist:
                os.chmod(prod, 0o755)
            q = os.path.join(r, "build.FAILED")
            moved = sorted(n for _r, _d, ns in os.walk(q) for n in ns) if os.path.isdir(q) else []
            return (p.returncode, moved, read(os.path.join(r, "repo", "prj", "nbproject", "configurations.xml")),
                    os.path.exists(os.path.join(prod, "daqifi.X.production.hex")),
                    os.path.exists(os.path.join(r, "repo", "asset.hex")), p.stdout + p.stderr)
        want_q = ["asset.FAILED-unverified.hex", "daqifi.X.production.FAILED-unverified.hex"]
        rc, moved, cfg, hexleft, assetleft, out = run_cleanup("sigterm_rc0", False)
        ck("an exit before the last line with status 0 (as a SIGTERM gives): nonzero, all moved, cfg restored",
           rc != 0 and moved == want_q and cfg == "original\n" and not hexleft and not assetleft,
           "rc=%d %r %r %s" % (rc, moved, cfg, out[-300:]))
        rc, moved, cfg, hexleft, assetleft, out = run_cleanup("complete", True)
        ck("a completed cut: exit 0, dist/ gone, assets kept, cfg restored",
           rc == 0 and moved == [] and not hexleft and assetleft and cfg == "original\n",
           "rc=%d %r %s" % (rc, moved, out[-300:]))
        if os.geteuid() != 0:   # root ignores the mode, so dist/ could not be locked
            rc, moved, cfg, hexleft, assetleft, out = run_cleanup("dist_locked", True, lock_dist=True)
            ck("a completed cut whose dist/ cannot be removed exits 3", rc == 3,
               "rc=%d %s" % (rc, out[-300:]))
        # The sleep lets head exit before the trap's first write, so the write
        # really meets a closed pipe.
        rc, moved, cfg, hexleft, assetleft, out = run_cleanup("sigpipe", False, pre="sleep 0.5",
                                                              pipe_closed=True)
        ck("stdout closed (SIGPIPE): the trap still restores and moves everything",
           rc != 0 and moved == want_q and cfg == "original\n" and not hexleft and not assetleft,
           "rc=%d %r %r" % (rc, moved, cfg))
        # ---- a signal mid-build (#1767 r5): cleanup must wait for the foreground step ----
        ck("the TERM/HUP/INT traps are set right after the EXIT trap", sig is not None)
        import signal, time
        for name, signum, want_rc in (("TERM", signal.SIGTERM, 143), ("HUP", signal.SIGHUP, 129)):
            d = os.path.join(tmp, "sig_" + name)
            os.makedirs(d)
            write(os.path.join(d, "s.sh"), "\n".join([
                'D="%s"' % d,
                'cleanup() { if [ -e "$D/late" ]; then echo after > "$D/seen"; else echo BEFORE > "$D/seen"; fi; }',
                "trap cleanup EXIT",
                sig.group(1) if sig else "true",
                '( sleep 2; touch "$D/late" )', ""]))
            p = subprocess.Popen(["bash", os.path.join(d, "s.sh")])
            time.sleep(0.7)
            p.send_signal(signum)
            rc = p.wait()
            time.sleep(2.5)   # let an orphaned "build" finish, so a too-early cleanup is visible
            seen = read(os.path.join(d, "seen")).strip() if os.path.exists(os.path.join(d, "seen")) else "none"
            ck("SIG%s during the build: cleanup runs after the build ends, exit %d" % (name, want_rc),
               rc == want_rc and seen == "after", "rc=%d seen=%s" % (rc, seen))
        rc, moved, cfg, hexleft, assetleft, out = run_cleanup("term_in_cleanup", False, term_in_cleanup=True)
        mk = read(os.path.join(tmp, "c_term_in_cleanup", "repo", "prj", "nbproject", "Makefile-default.mk"))
        ck("a TERM that arrives while cleanup runs does not end it: the makefile strip after the regen still ran",
           rc != 0 and "DAQIFI_BUILD_KIND" not in mk and cfg == "original\n" and moved == want_q,
           "rc=%d mk=%r %s" % (rc, mk, out[-300:]))
        rc, moved, cfg, hexleft, assetleft, out = run_cleanup("foreign", False, foreign_asset=True)
        ck("a recorded name that is not this run's .part (ln refused it) is left in place, not quarantined",
           rc != 0 and moved == ["daqifi.X.production.FAILED-unverified.hex"] and assetleft
           and read(os.path.join(tmp, "c_foreign", "repo", "asset.hex")) == "someone else's\n", out[-300:])
        ck("put_asset records the name BEFORE linking it",
           re.search(r'put_asset\(\) \{[^}]*\n  ASSETS_MADE\+=\("\$PWD/\$2"\)\n  ln "\$ZIP_TMP/\$2\.part" "\$2"', src)
           is not None)
        # ---- put_asset + cleanup verbatim, with an ln that TERMs its parent while it links ----
        pa = re.search(r"\nput_asset\(\) \{\n.*?\n\}\n", src, re.S)
        def run_put(name, foreign):
            r = os.path.join(tmp, "p_" + name)
            prod = os.path.join(r, "repo", "prj", "dist", "default", "production")
            write(os.path.join(prod, "daqifi.X.production.hex"), ":00000001FF\n")
            write(os.path.join(r, "repo", "prj", "nbproject", "configurations.xml"), "flipped\n")
            write(os.path.join(r, "repo", "prj", "nbproject", "Makefile-default.mk"), "x\n")
            write(os.path.join(r, "backup.xml"), "original\n")
            write(os.path.join(r, "build.log"), "log\n")
            write(os.path.join(r, "src.hex"), ":00000001FF\n")
            os.makedirs(os.path.join(r, "repo", ".cut_release.T"))
            if foreign:
                write(os.path.join(r, "repo", "asset.hex"), "someone else's\n")
            write(os.path.join(r, "bin", "ln"), '#!/bin/bash\nkill -TERM "$PPID"; sleep 0.3; exec /bin/ln "$@"\n')
            os.chmod(os.path.join(r, "bin", "ln"), 0o755)
            script = "\n".join([
                "set -euo pipefail", block,
                "say() { printf '\\n=== %s ===\\n' \"$*\"; }",
                "powershell.exe() { return 0; }", "wslpath() { echo x; }",
                "die() { echo \"FATAL: $*\" >&2; exit 1; }",
                'REPO="%s/repo" PRJ=prj CFG="%s/repo/prj/nbproject/configurations.xml"' % (r, r),
                'BACKUP_CFG="%s/backup.xml" BUILD_LOG="%s/build.log" FAILED_DIR="%s/build.FAILED"' % (r, r, r),
                'BUILD_STARTED=1 KEEP_BL_MK=0 ZIP_TMP="%s/repo/.cut_release.T" PRJGEN_WIN=x ASSETS_MADE=()' % r,
                "CUT_COMPLETE=0",
                fn.group(0) if fn else "cleanup() { :; }",
                "trap cleanup EXIT", sig.group(1) if sig else "true",
                pa.group(0) if pa else "put_asset() { :; }",
                'cd "%s/repo"; PATH="%s/bin:$PATH"' % (r, r),
                'put_asset "%s/src.hex" asset.hex' % r,
                "echo NOT-REACHED", ""])
            write(os.path.join(r, "run.sh"), script)
            p = subprocess.run(["bash", os.path.join(r, "run.sh")], capture_output=True, text=True)
            q = os.path.join(r, "build.FAILED")
            moved = sorted(n for _r, _d, ns in os.walk(q) for n in ns) if os.path.isdir(q) else []
            a = os.path.join(r, "repo", "asset.hex")
            return p.returncode, moved, (read(a) if os.path.exists(a) else None), p.stdout + p.stderr
        rc, moved, asset, out = run_put("term_during_ln", False)
        ck("a TERM that lands while put_asset links: exit 143, the placed asset is quarantined, none left in the root",
           rc == 143 and moved == want_q and asset is None and "NOT-REACHED" not in out, "rc=%d moved=%r %s" % (rc, moved, out[-300:]))
        rc, moved, asset, out = run_put("term_during_refused_ln", True)
        ck("a TERM while ln refuses a name that already existed: that file is left untouched",
           rc == 143 and moved == ["daqifi.X.production.FAILED-unverified.hex"] and asset == "someone else's\n",
           "rc=%d moved=%r asset=%r %s" % (rc, moved, asset, out[-300:]))
        ck("the flip uses add_build_kind_macro",
           re.search(r'add_build_kind_macro "\$FLIPPED_EX" "\$FLIPPED_CFG" "\$MCLN"', src) is not None)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("\n===== selftest_cut_release_build_kind: %s =====" % ("PASS" if not fails else "%d FAIL" % fails))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
