"""An install killed mid-way leaves dpkg's updates/ journal behind; every later apt-get then
fails with "dpkg was interrupted" (log T019, ledger row 335). The emulator install and the apt
wrappers must run `dpkg --configure -a` first, once, and fail loudly if that fails."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
EMULATORS = TOOLS / "linuxfs/overlay/usr/local/bin/droiddeck-emulators"
RECOVER = TOOLS / "linuxfs/overlay/usr/local/bin/droiddeck-apt-recover"
WRAPPERS = ["apt", "apt-get", "aptitude"]

APT_STUB = """#!/bin/bash
echo "apt-get $*" >> "$LOG"
if ls "$ADMIN/updates" 2>/dev/null | grep -qE '^[0-9]+$'; then
  echo "E: dpkg was interrupted, you must manually run 'dpkg --configure -a' to correct the problem. " >&2
  exit 100
fi
exit 0
"""
DPKG_STUB = """#!/bin/bash
echo "dpkg $*" >> "$LOG"
[ -n "${DPKG_FAILS:-}" ] && { echo "dpkg: error processing package foo (--configure)" >&2; exit 1; }
rm -f "$ADMIN"/updates/[0-9]*
exit 0
"""


class Base(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.top = Path(t.name)
        self.admin = self.top / "dpkg"
        (self.admin / "updates").mkdir(parents=True)
        self.log = self.top / "log"
        self.log.write_text("")
        self.bin = self.top / "bin"
        self.bin.mkdir()
        for name, body in (("apt-get", APT_STUB), ("dpkg", DPKG_STUB)):
            (self.bin / name).write_text(body)
            (self.bin / name).chmod(0o755)
        root = self.bin / "droiddeck-root"
        root.write_text('#!/bin/bash\nexec "$@"\n')
        root.chmod(0o755)
        for name in ("flatpak",):
            (self.bin / name).write_text("#!/bin/bash\necho \"$0 $*\" >> \"$LOG\"\n")
            (self.bin / name).chmod(0o755)
        self.env = dict(os.environ, PATH="%s:%s" % (self.bin, os.environ["PATH"]), LOG=str(self.log),
                        ADMIN=str(self.admin), DPKG_ADMINDIR=str(self.admin),
                        DROIDDECK_DPKG=str(self.bin / "dpkg"))

    def interrupt(self):
        (self.admin / "updates/0000").write_text("journal")

    def calls(self):
        return self.log.read_text().splitlines()


class EmulatorsTest(Base):
    def run_install(self):
        text = EMULATORS.read_text()
        text = text.replace("/usr/bin/apt-get", str(self.bin / "apt-get"))
        text = text.replace("/usr/local/bin/droiddeck-apt-recover", str(RECOVER))
        # DroidDeck 0.7.x installs PPSSPP through its own droiddeck-flatpak helper: the flatpak stub stands in for it
        text = text.replace("/usr/bin/python3 /usr/local/bin/droiddeck-flatpak ", str(self.bin / "flatpak") + " ")
        text = text.replace("/usr/local/bin/PPSSPPSDL", str(self.top / "PPSSPPSDL"))
        script = self.top / "emulators"
        script.write_text(text)
        return subprocess.run(["bash", str(script), "install"], env=self.env, capture_output=True,
                              text=True, timeout=60)

    def test_clean_state_runs_no_recovery(self):
        r = self.run_install()
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertFalse([c for c in self.calls() if c.startswith("dpkg")])

    def test_interrupted_state_is_recovered_then_installs(self):
        self.interrupt()
        r = self.run_install()
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        calls = self.calls()
        self.assertEqual(1, len([c for c in calls if c.startswith("dpkg --configure -a")]), calls)
        self.assertLess(calls.index([c for c in calls if c.startswith("dpkg")][0]),
                        calls.index([c for c in calls if c.startswith("apt-get install")][0]))
        self.assertIn("WARN", r.stdout + r.stderr)

    def test_failed_recovery_is_a_visible_failure(self):
        self.interrupt()
        self.env["DPKG_FAILS"] = "1"
        r = self.run_install()
        self.assertEqual(1, r.returncode)
        self.assertIn("== FAIL dpkg --configure -a", r.stdout)
        self.assertFalse([c for c in self.calls() if c.startswith("apt-get install")])


class RecoverTest(Base):
    def run_recover(self):
        return subprocess.run(["bash", str(RECOVER)], env=self.env, capture_output=True, text=True, timeout=60)

    def test_clean_is_silent_noop(self):
        r = self.run_recover()
        self.assertEqual(0, r.returncode)
        self.assertEqual("", r.stdout + r.stderr)
        self.assertEqual([], self.calls())

    def test_interrupted_runs_configure_and_reports_found(self):
        self.interrupt()
        r = self.run_recover()
        self.assertEqual(10, r.returncode, r.stderr)
        self.assertIn("WARN", r.stderr)
        self.assertIn("updates", r.stderr)
        self.assertEqual(["dpkg --configure -a --force-confold"], self.calls())

    def test_failure_exits_1_with_clear_line(self):
        self.interrupt()
        self.env["DPKG_FAILS"] = "1"
        r = self.run_recover()
        self.assertEqual(1, r.returncode)
        self.assertIn("ERROR", r.stderr)


class WrapperTest(Base):
    def run_wrapper(self, name, *args):
        text = (TOOLS / "ubuntu/overlay-runtime/usr/local/bin" / name).read_text()
        text = text.replace("/usr/local/bin/droiddeck-apt-recover", str(RECOVER))
        text = text.replace("/usr/local/bin/sudo", str(self.bin / "sudo"))
        text = text.replace("/usr/bin/%s" % name, str(self.bin / name))
        text = text.replace('"$(id -u)" != 0', "true")
        script = self.top / ("w-" + name)
        script.write_text(text)
        (self.bin / "sudo").write_text('#!/bin/bash\nexec "$@"\n')
        (self.bin / "sudo").chmod(0o755)
        if name != "apt-get":
            (self.bin / name).write_text(APT_STUB.replace("apt-get $*", name + " $*"))
            (self.bin / name).chmod(0o755)
        return subprocess.run(["bash", str(script), *args], env=self.env, capture_output=True, text=True, timeout=60)

    def test_install_recovers_first_and_update_does_too(self):
        for name in WRAPPERS:
            self.log.write_text("")
            self.interrupt()
            r = self.run_wrapper(name, "install", "-y", "vlc")
            self.assertEqual(0, r.returncode, name + r.stderr)
            self.assertEqual("dpkg --configure -a --force-confold", self.calls()[0], name)

    def test_readonly_verbs_do_not_recover(self):
        for name in WRAPPERS:
            self.log.write_text("")
            self.interrupt()
            self.run_wrapper(name, "search", "vlc")
            self.assertFalse([c for c in self.calls() if c.startswith("dpkg")], name)


RESTORE = TOOLS / "ubuntu/overlay-runtime/usr/share/droiddeck/apt/restore"
PK_SERVICE = TOOLS / "ubuntu/overlay-desktop/usr/share/droiddeck/system-services/org.freedesktop.PackageKit.service"
PK_WRAPPER = TOOLS / "linuxfs/overlay/usr/local/bin/droiddeck-packagekitd"


class RestoreTest(Base):
    def run_root_block(self):
        text = RESTORE.read_text()
        body = text.split("<<'ROOT' || ok=0\n", 1)[1].split("\nROOT\n", 1)[0]
        body = body.replace("/usr/local/bin/droiddeck-apt-recover", str(RECOVER))
        script = self.top / "root-block"
        script.write_text(body)
        state = self.top / "state"
        state.mkdir()
        (state / "packages.txt").write_text("vlc\n")
        (self.bin / "apt-cache").write_text("#!/bin/bash\nexit 0\n")
        (self.bin / "apt-cache").chmod(0o755)
        return subprocess.run(["bash", "-s", str(state)], stdin=script.open(), env=self.env,
                              capture_output=True, text=True, timeout=60)

    def test_restore_recovers_before_apt_get(self):
        self.interrupt()
        r = self.run_root_block()
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        calls = self.calls()
        self.assertTrue(calls[0].startswith("dpkg --configure -a"), calls)

    def test_restore_clean_runs_no_recovery(self):
        r = self.run_root_block()
        self.assertEqual(0, r.returncode, r.stdout + r.stderr)
        self.assertFalse([c for c in self.calls() if c.startswith("dpkg")])

    def test_restore_fails_when_recovery_fails(self):
        self.interrupt()
        self.env["DPKG_FAILS"] = "1"
        r = self.run_root_block()
        self.assertEqual(1, r.returncode)
        self.assertFalse([c for c in self.calls() if c.startswith("apt-get")])


class PackageKitTest(Base):
    def run_pk(self):
        self.assertIn("droiddeck-packagekitd", PK_SERVICE.read_text())
        text = PK_WRAPPER.read_text()
        text = text.replace("/usr/local/bin/droiddeck-apt-recover", str(RECOVER))
        text = text.replace("/usr/libexec/packagekitd", str(self.bin / "packagekitd"))
        (self.bin / "packagekitd").write_text('#!/bin/bash\necho packagekitd >> "$LOG"\n')
        (self.bin / "packagekitd").chmod(0o755)
        script = self.top / "pk"
        script.write_text(text)
        return subprocess.run(["bash", str(script)], env=self.env, capture_output=True, text=True, timeout=60)

    def test_recovers_before_packagekitd(self):
        self.interrupt()
        self.run_pk()
        calls = self.calls()
        self.assertTrue(calls[0].startswith("dpkg --configure -a"), calls)
        self.assertEqual("packagekitd", calls[-1])

    def test_clean_starts_packagekitd_without_recovery(self):
        self.run_pk()
        self.assertEqual(["packagekitd"], self.calls())

    def test_failed_recovery_still_starts_packagekitd_and_logs_error(self):
        self.interrupt()
        self.env["DPKG_FAILS"] = "1"
        r = self.run_pk()
        self.assertIn("ERROR", r.stderr)
        self.assertEqual("packagekitd", self.calls()[-1])


if __name__ == "__main__":
    unittest.main()
