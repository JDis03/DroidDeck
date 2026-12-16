"""Prefix file links (v2): Proton's copied, byte-identical prefix files become symlinks into one
read-only store while the game is not running, and real files again before any Proton verb (Android denies hardlinks)."""
import errno
import hashlib
import os
from pathlib import Path
import runpy
import stat
import sys
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
M = runpy.run_path(os.environ.get("PFXLINKS_MODULE") or str(BIN / "droiddeck-pfxlinks"))  # red runs point it at the old code

BIG = 64 * 1024
FILES = {  # path under pfx/ -> (kind, content seed)
    "drive_c/windows/system32/d3d11.dll": ("A", b"dxvk"),
    "drive_c/Program Files (x86)/Steam/steamclient64.dll": ("A", b"steamclient"),
    "drive_c/windows/system32/msvcp140.dll": ("B", b"msvcp"),
    "drive_c/windows/syswow64/vcruntime140.dll": ("B", b"vcrt"),
    "drive_c/windows/system32/comctl32.dll": ("C", b"comctl"),
}
SAVE = "drive_c/users/steamuser/AppData/Roaming/Game/save.dat"


def blob(seed, size=BIG):
    return (seed * (size // len(seed) + 1))[:size]


def sha(data):
    return hashlib.sha256(data).hexdigest()


class PfxLinksBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.compat_root = root / "steamapps/compatdata"
        self.store = root / "store"
        self.games = [self.make_prefix("1001"), self.make_prefix("1002")]

    def tearDown(self):
        for path in Path(self.tmp.name).rglob("*"):  # store files are read-only
            if path.is_file() and not path.is_symlink():
                os.chmod(path, 0o644)
        self.tmp.cleanup()

    def make_prefix(self, appid, files=FILES):
        compat = self.compat_root / appid
        pfx = compat / "pfx"
        tracked = []
        for rel, (_, seed) in files.items():
            p = pfx / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(blob(seed))
            os.chmod(p, 0o644)
            tracked.append(rel)
        save = pfx / SAVE
        save.parent.mkdir(parents=True, exist_ok=True)
        save.write_bytes(blob(b"save" + appid.encode()))
        (pfx / "drive_c/windows/system32/tiny.dll").write_bytes(b"x" * 100)
        tracked.append("drive_c/windows/system32/tiny.dll")
        (compat / "tracked_files").write_text("drive_c/\n" + "\n".join(tracked) + "\n")
        return compat

    def relink_all(self, running=lambda compat: False):
        return [M["relink"](str(c), str(self.store), server_running=running) for c in self.games]


class RelinkTest(PfxLinksBase):
    def test_a_tracked_identical_files_become_links_into_one_read_only_store(self):
        stats = self.relink_all()
        self.assertEqual(len(FILES), stats[0]["linked"])
        for compat in self.games:
            for rel, (_, seed) in FILES.items():
                p = compat / "pfx" / rel
                self.assertTrue(p.is_symlink(), rel)
                target = Path(os.readlink(p))
                self.assertTrue(target.is_absolute())
                self.assertEqual(self.store.resolve(), target.parent.resolve())
                self.assertEqual(blob(seed), p.read_bytes())
                self.assertEqual(0, os.stat(target).st_mode & 0o222, "store file must be read-only")
        self.assertEqual(len(FILES), len([f for f in self.store.iterdir() if not f.name.startswith(".")]))
        self.assertGreater(stats[1]["saved"], 0)

    def test_a_a_write_through_a_link_is_denied_and_the_store_file_is_unchanged(self):
        # A build that knows no links (v0.5.6 after a downgrade) writes the prefix's files in place: through a link that must
        # be 'access denied' by the 0444 store file, never a change to the bytes every other prefix links to.
        if os.geteuid() == 0:
            self.skipTest("root bypasses the file mode")
        self.relink_all()
        for compat in self.games:
            for rel, (_, seed) in FILES.items():
                p = compat / "pfx" / rel
                target = Path(os.readlink(p))
                before = target.read_bytes()
                for mode in ("r+b", "wb", "ab"):
                    with self.assertRaises(PermissionError, msg=f"{rel} {mode}"):
                        open(p, mode).close()
                with self.assertRaises(PermissionError):
                    os.truncate(p, 0)
                self.assertEqual(errno.EACCES, self._write_errno(p))
                self.assertTrue(p.is_symlink(), rel)
                self.assertEqual(before, target.read_bytes(), rel)
                self.assertEqual(blob(seed), p.read_bytes(), rel)

    def test_a_a_replace_and_remove_over_a_link_work_and_leave_the_store_file_alone(self):
        # What v0.5.6's own writers do (droiddeck-wincomponents / game-env: copy to a temp file, os.replace over the target;
        # Proton's try_copy: os.remove, then copy) works on a link and never touches the store: only an in-place write by a
        # program inside Wine (a redist installer) is denied.
        self.relink_all()
        compat = self.games[0]
        rel = "drive_c/windows/system32/msvcp140.dll"
        p = compat / "pfx" / rel
        store_file = Path(os.readlink(p))
        before = store_file.read_bytes()
        temp = p.with_name(p.name + ".tmp-down")
        temp.write_bytes(b"new bytes")
        os.replace(temp, p)
        self.assertFalse(p.is_symlink())
        self.assertEqual(b"new bytes", p.read_bytes())
        self.assertEqual(before, store_file.read_bytes())
        q = self.games[1] / "pfx" / rel  # the other prefix still links to the same unchanged store file
        self.assertTrue(q.is_symlink())
        self.assertEqual(before, q.read_bytes())
        os.remove(q)
        q.write_bytes(b"proton copy")
        self.assertEqual(before, store_file.read_bytes())

    @staticmethod
    def _write_errno(path):
        try:
            os.close(os.open(path, os.O_WRONLY))
        except OSError as e:
            return e.errno
        return 0

    def test_a_never_touches_untracked_or_tiny_files(self):
        self.relink_all()
        for compat in self.games:
            save = compat / "pfx" / SAVE
            self.assertFalse(save.is_symlink())
            self.assertEqual(blob(b"save" + compat.name.encode()), save.read_bytes())
            self.assertFalse((compat / "pfx/drive_c/windows/system32/tiny.dll").is_symlink())

    def test_a_never_links_registry_or_user_files_even_when_tracked(self):
        # S10+ dry run 11-20: Proton's tracked_files lists user.reg / system.reg (copied from default_pfx once); Wine rewrites them
        for compat in self.games:
            for rel in ("user.reg", "system.reg", "drive_c/users/steamuser/Documents/big.bin"):
                p = compat / "pfx" / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(blob(b"state"))
            with open(compat / "tracked_files", "a") as f:
                f.write("user.reg\nsystem.reg\ndrive_c/users/steamuser/Documents/big.bin\n")
        self.relink_all()
        for compat in self.games:
            for rel in ("user.reg", "system.reg", "drive_c/users/steamuser/Documents/big.bin"):
                self.assertFalse((compat / "pfx" / rel).is_symlink(), rel)

    def test_a_relink_is_idempotent(self):
        self.relink_all()
        again = self.relink_all()
        self.assertEqual(0, again[0]["linked"])
        for rel in FILES:
            self.assertTrue((self.games[0] / "pfx" / rel).is_symlink())

    def test_a_manifest_names_every_link_with_kind(self):
        self.relink_all()
        rows = [l.split("\t") for l in (self.games[0] / "droiddeck-pfxlinks.tsv").read_text().splitlines() if l and not l.startswith("#")]
        got = {r[0]: r[3] for r in rows}
        self.assertEqual({rel: kind for rel, (kind, _) in FILES.items()}, got)

    def test_f_prefix_with_running_wineserver_is_never_relinked(self):
        stats = M["relink"](str(self.games[0]), str(self.store), server_running=lambda compat: True)
        self.assertEqual("wineserver running", stats["skipped"])
        for rel in FILES:
            self.assertFalse((self.games[0] / "pfx" / rel).is_symlink())

    def test_c_leftover_temp_from_a_kill_is_cleaned_and_file_stays_valid(self):
        rel = "drive_c/windows/system32/msvcp140.dll"
        p = self.games[0] / "pfx" / rel
        tmp = p.with_name(p.name + ".pfxl-new")
        os.symlink("/nonexistent/half-made", tmp)  # killed between symlink() and rename()
        self.relink_all()
        self.assertFalse(os.path.lexists(tmp))
        self.assertEqual(blob(b"msvcp"), p.read_bytes())

    def test_g_file_proton_rewrote_with_new_content_gets_its_own_store_entry(self):
        self.relink_all()
        rel = "drive_c/windows/system32/msvcp140.dll"
        p = self.games[0] / "pfx" / rel
        old_target = os.readlink(p)
        os.remove(p)  # Proton's try_copy: remove, then a full copy of the new build's file
        p.write_bytes(blob(b"msvcp-new"))
        M["relink"](str(self.games[0]), str(self.store), server_running=lambda compat: False)
        self.assertTrue(p.is_symlink())
        self.assertNotEqual(old_target, os.readlink(p))
        self.assertEqual(blob(b"msvcp-new"), p.read_bytes())
        self.assertEqual(blob(b"msvcp"), (self.games[1] / "pfx" / rel).read_bytes(), "the other prefix keeps its bytes")

    def test_changed_file_never_points_at_other_bytes(self):
        rel = "drive_c/windows/system32/comctl32.dll"
        (self.games[1] / "pfx" / rel).write_bytes(blob(b"patched-by-a-game"))
        self.relink_all()
        self.assertEqual(blob(b"comctl"), (self.games[0] / "pfx" / rel).read_bytes())
        self.assertEqual(blob(b"patched-by-a-game"), (self.games[1] / "pfx" / rel).read_bytes())


class MaterializeTest(PfxLinksBase):
    def test_b_redist_and_other_copies_are_real_files_again_and_per_launch_ones_stay_links(self):
        self.relink_all()
        stats = M["materialize"](str(self.games[0]), str(self.store), free_floor=0)
        self.assertEqual(3, stats["materialized"])
        self.assertIsNone(stats["skipped"])
        for rel, (kind, seed) in FILES.items():
            p = self.games[0] / "pfx" / rel
            if kind == "A":
                self.assertTrue(p.is_symlink(), rel + ": Proton re-copies it at launch itself")
            else:
                self.assertFalse(p.is_symlink(), rel)
                self.assertEqual(blob(seed), p.read_bytes())
                self.assertEqual(0o644, stat.S_IMODE(os.stat(p).st_mode))
        self.assertTrue((self.games[1] / "pfx/drive_c/windows/system32/msvcp140.dll").is_symlink(), "only the launched prefix")

    def test_c_leftover_temp_at_launch_is_cleaned(self):
        self.relink_all()
        p = self.games[0] / "pfx/drive_c/windows/system32/msvcp140.dll"
        tmp = p.with_name(p.name + ".pfxl-new")
        tmp.write_bytes(b"half")
        M["materialize"](str(self.games[0]), str(self.store), free_floor=0)
        self.assertFalse(os.path.lexists(tmp))
        self.assertEqual(blob(b"msvcp"), p.read_bytes())

    def test_d_low_space_keeps_links_and_says_so(self):
        self.relink_all()

        class Vfs:
            f_bavail, f_frsize = 10, 4096

        stats = M["materialize"](str(self.games[0]), str(self.store), free_floor=1 << 30, statvfs=lambda path: Vfs)
        self.assertEqual("low space", stats["skipped"])
        self.assertEqual(3, stats["links_kept"])
        self.assertTrue((self.games[0] / "pfx/drive_c/windows/system32/msvcp140.dll").is_symlink())

    def test_materialize_without_manifest_is_a_no_op(self):
        stats = M["materialize"](str(self.games[0]), str(self.store), free_floor=0)
        self.assertEqual(0, stats["materialized"])
        self.assertIsNone(stats["skipped"])


class InterruptedRelinkTest(PfxLinksBase):
    """A relink stopped part way (the app closed right after the game, the store's disk full) must never leave a link the
    manifest does not name: such a link is never made real before a Proton verb or by revert, and gc deletes its store
    file (the game's DLL is then gone)."""

    def assert_every_file_intact(self, games=None):
        for compat in games or self.games:
            for rel, (_, seed) in FILES.items():
                p = compat / "pfx" / rel
                self.assertTrue(os.path.exists(p), "dangling link: %s" % p)
                self.assertEqual(blob(seed), p.read_bytes(), str(p))

    def test_h_stop_between_links_and_manifest_then_relink_and_gc_keeps_every_file(self):
        g = M["relink"].__globals__
        real = g["write_manifest"]

        def killed(compat, rows):
            raise KeyboardInterrupt("killed before the manifest was written")

        g["write_manifest"] = killed
        try:
            for compat in self.games:
                with self.assertRaises(KeyboardInterrupt):
                    M["relink"](str(compat), str(self.store), server_running=lambda c: False)
        finally:
            g["write_manifest"] = real
        self.relink_all()
        M["gc"](str(self.store), str(self.compat_root))
        self.assert_every_file_intact()
        for compat in self.games:  # and revert still makes every link real
            M["revert"](str(compat), str(self.store))
            for rel in FILES:
                self.assertFalse((compat / "pfx" / rel).is_symlink(), rel)
        self.assert_every_file_intact()

    def test_i_store_out_of_space_mid_relink_returns_and_names_every_link(self):
        g = M["relink"].__globals__
        real = g["put_in_store"]
        calls = []

        def full(path, digest, size, store):
            calls.append(path)
            if len(calls) == 3:
                raise OSError(28, "No space left on device")
            return real(path, digest, size, store)

        g["put_in_store"] = full
        try:
            try:
                stats = M["relink"](str(self.games[0]), str(self.store), server_running=lambda c: False)
            except OSError as error:
                self.fail("relink raised %r" % error)
        finally:
            g["put_in_store"] = real
        self.assertGreaterEqual(stats["kept"], 1)
        rows = M["read_manifest"](str(self.games[0]))
        pfx = self.games[0] / "pfx"
        for rel in FILES:
            if (pfx / rel).is_symlink():
                self.assertIn(rel, rows)
        M["revert"](str(self.games[0]), str(self.store))
        for rel in FILES:
            self.assertFalse((pfx / rel).is_symlink(), rel)
        self.assert_every_file_intact([self.games[0]])


class StaleRowTest(PfxLinksBase):
    """A Proton switch rewrites a linked file and appends its own list to tracked_files (a file can be listed twice): the
    manifest row must follow the content the link now points at, or gc deletes that store file and the DLL dangles (a G720 tablet,
    11-24: GE-Proton11-12 -> DroidDeck-Proton 11-11.10, two nvcuda.dll links into removed store files, revert-all '1 left')."""

    REL = "drive_c/windows/system32/comctl32.dll"

    def proton_rewrites(self, compat, seed, twice=True):
        p = compat / "pfx" / self.REL
        os.remove(p)  # Proton's update replaces the link with its own copy
        p.write_bytes(blob(seed))
        if twice:
            with open(compat / "tracked_files", "a") as f:
                f.write(self.REL + "\n")  # the new Proton's list appended: the file is named twice

    def test_k_file_named_twice_after_a_proton_switch_keeps_its_new_store_file(self):
        self.relink_all()
        for compat in self.games:
            self.proton_rewrites(compat, b"comctl-newproton")
        self.relink_all()
        M["gc"](str(self.store), str(self.compat_root))
        for compat in self.games:
            p = compat / "pfx" / self.REL
            self.assertTrue(os.path.exists(p), "dangling link: %s" % p)
            self.assertEqual(blob(b"comctl-newproton"), p.read_bytes())
            self.assertEqual(sha(blob(b"comctl-newproton")), M["read_manifest"](str(compat))[self.REL]["sha"])

    def test_l_a_row_that_names_other_bytes_than_its_link_is_corrected(self):
        self.relink_all()
        compat = self.games[0]
        rows = M["read_manifest"](str(compat))
        rows[self.REL] = dict(rows[self.REL], sha="0" * 64)  # a stale row (e.g. written by an older build)
        M["write_manifest"](str(compat), rows)
        self.relink_all()
        self.assertEqual(sha(blob(b"comctl")), M["read_manifest"](str(compat))[self.REL]["sha"])
        M["gc"](str(self.store), str(self.compat_root))
        p = compat / "pfx" / self.REL
        self.assertTrue(os.path.exists(p), "dangling link: %s" % p)
        M["revert"](str(compat), str(self.store))
        self.assertFalse(p.is_symlink())
        self.assertEqual(blob(b"comctl"), p.read_bytes())


class TwoLibrariesTest(PfxLinksBase):
    """Steam libraries can live in several places (an added library on a card): gc after a game in one library must not
    delete store files that prefixes of another library link to, also while that library is not mounted."""

    LIB2 = {"drive_c/windows/system32/msvcp140.dll": ("B", b"msvcp-lib2"),
            "drive_c/windows/system32/comctl32.dll": ("C", b"comctl-lib2")}

    def setUp(self):
        super().setUp()
        root = Path(self.tmp.name)
        self.lib2 = root / "card/steamapps/compatdata"
        saved, self.compat_root = self.compat_root, self.lib2
        self.other = self.make_prefix("2001", files=self.LIB2)
        self.compat_root = saved
        self.relink_all()
        M["relink"](str(self.other), str(self.store), server_running=lambda c: False)

    def other_intact(self):
        for rel, (_, seed) in self.LIB2.items():
            p = self.other / "pfx" / rel
            self.assertTrue(p.is_symlink(), rel)
            self.assertTrue(os.path.exists(p), "dangling link: %s" % p)
            self.assertEqual(blob(seed), p.read_bytes())

    def test_j_gc_in_one_library_keeps_what_another_library_links_to(self):
        M["gc"](str(self.store), str(self.compat_root))
        self.other_intact()

    def test_j_gc_while_the_other_library_is_unmounted_keeps_its_store_files(self):
        card = self.lib2.parents[1]
        away = card.with_name("card-away")
        os.rename(card, away)  # card taken out
        M["gc"](str(self.store), str(self.compat_root))
        os.rename(away, card)
        self.other_intact()

    def test_j_gc_after_a_prefix_is_deleted_drops_its_store_files(self):
        for path in sorted(self.other.rglob("*"), reverse=True):
            if path.is_symlink() or path.is_file():
                path.unlink()
            elif path.is_dir():
                path.rmdir()
        self.other.rmdir()  # the game uninstalled: Steam removes its compatdata
        M["gc"](str(self.store), str(self.compat_root))
        names = {f.name for f in self.store.iterdir() if not f.name.startswith(".")}
        self.assertNotIn(sha(blob(b"msvcp-lib2")), names)
        self.assertIn(sha(blob(b"msvcp")), names)


class GcAndSwitchTest(PfxLinksBase):
    def test_e_gc_drops_only_unreferenced_store_files(self):
        self.relink_all()
        rel = "drive_c/windows/system32/comctl32.dll"
        for compat in self.games:  # both prefixes get a new comctl32 (Proton update): the old store file is orphaned
            p = compat / "pfx" / rel
            os.remove(p)
            p.write_bytes(blob(b"comctl-v2"))
            M["relink"](str(compat), str(self.store), server_running=lambda c: False)
        removed = M["gc"](str(self.store), str(self.compat_root))
        self.assertEqual(1, removed)
        names = {f.name for f in self.store.iterdir() if not f.name.startswith(".")}
        self.assertNotIn(sha(blob(b"comctl")), names)
        self.assertIn(sha(blob(b"comctl-v2")), names)
        self.assertIn(sha(blob(b"msvcp")), names)

    def test_switch_is_off_unless_set(self):
        self.assertFalse(M["enabled"]({}))
        self.assertTrue(M["enabled"]({"DD_PFX_LINKS": "1"}))
        self.assertFalse(M["enabled"]({"DD_PFX_LINKS": "0"}))

    def test_sizes_line_counts_prefixes_store_and_links(self):
        self.relink_all()
        line = M["sizes_line"](str(self.compat_root), str(self.store))
        self.assertIn("prefixes: 2", line)
        self.assertIn("linked 10", line)
        self.assertIn("store", line)


if __name__ == "__main__":
    unittest.main()


GAME_ENV = runpy.run_path(str(BIN / "droiddeck-game-env"))


class SendLogsLineTest(PfxLinksBase):
    def test_cli_sizes_prints_the_line_and_the_session_logs_it(self):
        import subprocess
        self.relink_all()
        out = subprocess.run([sys.executable, str(BIN / "droiddeck-pfxlinks"), "sizes", str(self.compat_root)], capture_output=True,
                             text=True, env=dict(os.environ, HOME=str(Path(self.tmp.name)))).stdout
        self.assertIn("prefixes: 2", out)
        session = (BIN / "droiddeck-session").read_text()
        self.assertIn('droiddeck-pfxlinks sizes "$HOME/.local/share/Steam/steamapps/compatdata"', session)
        self.assertIn("timeout 20", session)


class DryRunRevertTest(PfxLinksBase):
    def test_dry_run_changes_nothing(self):
        before = {p: p.read_bytes() for p in (self.games[0] / "pfx").rglob("*") if p.is_file()}
        stats = M["relink"](str(self.games[0]), str(self.store), server_running=lambda c: False, dry_run=True)
        self.assertEqual(len(FILES), stats["linked"])
        self.assertFalse(self.store.exists())
        self.assertFalse((self.games[0] / "droiddeck-pfxlinks.tsv").exists())
        for p, data in before.items():
            self.assertFalse(p.is_symlink())
            self.assertEqual(data, p.read_bytes())

    def test_revert_makes_every_file_real_and_identical_again(self):
        self.relink_all()
        M["revert"](str(self.games[0]), str(self.store))
        for rel, (_, seed) in FILES.items():
            p = self.games[0] / "pfx" / rel
            self.assertFalse(p.is_symlink(), rel)
            self.assertEqual(blob(seed), p.read_bytes())
            self.assertEqual(0o644, stat.S_IMODE(os.stat(p).st_mode))
        self.assertFalse((self.games[0] / "droiddeck-pfxlinks.tsv").exists())
        self.assertTrue((self.games[1] / "pfx/drive_c/windows/system32/d3d11.dll").is_symlink(), "only that prefix")


class GameEnvWiringTest(PfxLinksBase):
    def links(self):
        mod = dict(M)
        mod["STORE"] = str(self.store)
        return mod

    def test_switch_off_changes_nothing(self):
        self.relink_all()
        self.assertIsNone(GAME_ENV["pfx_materialize"](str(self.games[0]), {}, links=self.links()))
        self.assertTrue((self.games[0] / "pfx/drive_c/windows/system32/msvcp140.dll").is_symlink())
        self.assertIsNone(GAME_ENV["pfx_relink"](str(self.games[1]), "/nonexistent/proton", {}, links=self.links(), detach=False))

    def test_switch_on_materializes_before_and_relinks_after(self):
        self.relink_all()
        env = {"DD_PFX_LINKS": "1"}
        links = self.links()
        links["materialize"] = lambda compat, store: M["materialize"](compat, store, free_floor=0)
        GAME_ENV["pfx_materialize"](str(self.games[0]), env, links=links)
        p = self.games[0] / "pfx/drive_c/windows/system32/msvcp140.dll"
        self.assertFalse(p.is_symlink())
        links["relink"] = lambda compat, store: M["relink"](compat, store, server_running=lambda c: False)
        stats = GAME_ENV["pfx_relink"](str(self.games[0]), "/nonexistent/proton", env, links=links, detach=False)
        self.assertEqual(3, stats["linked"])
        self.assertTrue(p.is_symlink())

    def test_materialize_runs_before_every_other_prefix_writer_in_main(self):
        import inspect
        src = inspect.getsource(GAME_ENV["main"])
        first = src.index("pfx_materialize(")
        for writer in ("win_components(prefix_path", "repair_foreign_system_dlls(", "mark_install_scripts(", "free_user_path_backups("):
            self.assertLess(first, src.index(writer), writer)


class Roomy:
    f_bavail, f_frsize = 1 << 30, 4096  # 4 TB free


class Tight:
    f_bavail, f_frsize = 10, 4096


class RevertAllTest(PfxLinksBase):
    """The app's prefix sharing switch OFF (DD_PFX_LINKS=0): every linked prefix of every Steam library is real files again at the
    next session start (found through the store's .refs, also prefixes of an added library), only under the prefix's own lock with
    no wineserver for it and with room for its files + a margin; afterwards gc and the store goes when nothing is left in it."""

    LIB2 = TwoLibrariesTest.LIB2

    def setUp(self):
        super().setUp()
        root = Path(self.tmp.name)
        self.lib2 = root / "card/steamapps/compatdata"
        saved, self.compat_root = self.compat_root, self.lib2
        self.other = self.make_prefix("2001", files=self.LIB2)
        self.compat_root = saved
        self.relink_all()
        M["relink"](str(self.other), str(self.store), server_running=lambda c: False)

    def revert_all(self, running=lambda compat: False, statvfs=lambda path: Roomy):
        self.assertIn("revert_all", M, "droiddeck-pfxlinks has no revert-all")
        return M["revert_all"](str(self.store), [str(self.compat_root)], server_running=running, statvfs=statvfs)

    def assert_real(self, compat, files):
        for rel, (_, seed) in files.items():
            p = compat / "pfx" / rel
            self.assertFalse(p.is_symlink(), str(p))
            self.assertEqual(blob(seed), p.read_bytes(), str(p))
        self.assertFalse((compat / "droiddeck-pfxlinks.tsv").exists(), str(compat))

    def assert_linked(self, compat, files):
        for rel, (_, seed) in files.items():
            p = compat / "pfx" / rel
            self.assertTrue(p.is_symlink(), str(p))
            self.assertEqual(blob(seed), p.read_bytes(), str(p))

    def test_k_revert_all_makes_every_prefix_of_every_library_real_and_removes_the_store(self):
        stats = self.revert_all()
        for compat in self.games:
            self.assert_real(compat, FILES)
        self.assert_real(self.other, self.LIB2)  # found through .refs only: its library was not passed
        self.assertEqual(3, stats["reverted"])
        self.assertEqual({}, stats["left"])
        self.assertFalse(self.store.exists(), "the empty store must go")
        self.assertTrue(stats["store_removed"])

    def test_k_low_space_leaves_the_prefix_linked_and_says_why(self):
        stats = self.revert_all(statvfs=lambda path: Tight)
        for compat in self.games:
            self.assert_linked(compat, FILES)
        self.assert_linked(self.other, self.LIB2)
        self.assertEqual(0, stats["reverted"])
        self.assertEqual({"low space": 3}, stats["left"])
        self.assertTrue(self.store.is_dir(), "the store stays while prefixes link to it")
        self.assertFalse(stats["store_removed"])

    def test_k_margin_is_the_need_plus_one_gib(self):
        need = sum(BIG for _ in FILES)

        def vfs(path):
            class Just:
                f_frsize = 1
                f_bavail = need + (1 << 30) - 1  # one byte short of need + 1 GiB

            return Just

        stats = self.revert_all(statvfs=vfs)
        self.assertEqual(2, stats["left"].get("low space"))  # the card's prefix needs less (2 files) and fits
        self.assert_linked(self.games[0], FILES)
        self.assert_real(self.other, self.LIB2)

    def test_k_busy_prefix_is_left_alone(self):
        import fcntl
        fd = os.open(self.games[0] / "pfx.lock", os.O_RDWR | os.O_CREAT, 0o644)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)  # Proton setting up this prefix
            stats = self.revert_all(running=lambda compat: os.path.basename(compat) == "1002")  # a wineserver for 1002
        finally:
            os.close(fd)
        self.assert_linked(self.games[0], FILES)
        self.assert_linked(self.games[1], FILES)
        self.assert_real(self.other, self.LIB2)
        self.assertEqual({"busy": 2}, stats["left"])
        self.assertEqual(1, stats["reverted"])
        self.assertTrue(self.store.is_dir())
        for name in {sha(blob(seed)) for _, seed in FILES.values()}:  # gc keeps what the busy prefixes link to
            self.assertTrue((self.store / name).is_file(), name)
        again = self.revert_all()  # next session: the rest
        self.assertEqual(2, again["reverted"])
        for compat in self.games:
            self.assert_real(compat, FILES)
        self.assertFalse(self.store.exists())

    def test_k_revert_all_is_idempotent(self):
        self.revert_all()
        again = self.revert_all()
        self.assertEqual(0, again["reverted"])
        self.assertEqual({}, again["left"])
        for compat in self.games:
            self.assert_real(compat, FILES)
        self.assert_real(self.other, self.LIB2)

    def test_k_unmounted_library_is_left_alone_and_reverted_when_back(self):
        card = self.lib2.parents[1]
        away = card.with_name("card-away")
        os.rename(card, away)  # card taken out
        try:
            stats = self.revert_all()
        finally:
            os.rename(away, card)
        for compat in self.games:
            self.assert_real(compat, FILES)
        self.assertEqual({"library not there": 1}, stats["left"])
        self.assert_linked(self.other, self.LIB2)  # its links still find their store files
        self.assertTrue(self.store.is_dir())
        again = self.revert_all()
        self.assertEqual(1, again["reverted"])
        self.assert_real(self.other, self.LIB2)
        self.assertFalse(self.store.exists())

    def test_k_prefix_linked_before_refs_existed_is_found_in_the_given_library(self):
        for ref in (self.store / ".refs").iterdir():  # device rounds 1-2 builds wrote no reference files
            ref.unlink()
        stats = self.revert_all()
        for compat in self.games:
            self.assert_real(compat, FILES)
        self.assertEqual(2, stats["reverted"])

    def test_k_cli_prints_one_line(self):
        import subprocess
        home = Path(self.tmp.name) / "home"
        store = home / ".local/share/droiddeck-pfxstore"
        store.parent.mkdir(parents=True)
        os.rename(self.store, store)
        for compat in self.games + [self.other]:  # links follow the store's new place
            for rel in M["read_manifest"](str(compat)):
                p = compat / "pfx" / rel
                target = os.readlink(p)
                os.unlink(p)
                os.symlink(str(store / os.path.basename(target)), p)
        out = subprocess.run([sys.executable, str(BIN / "droiddeck-pfxlinks"), "revert-all", str(self.compat_root)], capture_output=True,
                             text=True, env=dict(os.environ, HOME=str(home)))
        self.assertEqual(0, out.returncode, out.stderr)
        lines = out.stdout.strip().splitlines()
        self.assertEqual(1, len(lines), out.stdout)
        self.assertIn("revert-all", lines[0])
        self.assertIn("3 prefix(es) made whole", lines[0])  # the card's prefix through its reference file
        self.assertFalse(any((c / "droiddeck-pfxlinks.tsv").exists() for c in self.games))


class SwitchOffAtLaunchTest(PfxLinksBase):
    """DD_PFX_LINKS=0 (the app's switch off): a game launched before the session-start revert reached its prefix gets that prefix
    made real first, under Proton's own prefix lock (waiting while revert-all works on it); unset keeps the old 'changes nothing'."""

    def links(self):
        mod = dict(M)
        mod["STORE"] = str(self.store)
        return mod

    def test_l_switch_off_reverts_the_launched_prefix_before_proton(self):
        self.relink_all()
        GAME_ENV["pfx_materialize"](str(self.games[0]), {"DD_PFX_LINKS": "0"}, links=self.links())
        for rel, (_, seed) in FILES.items():  # every kind, the per-launch ones too
            p = self.games[0] / "pfx" / rel
            self.assertFalse(p.is_symlink(), rel)
            self.assertEqual(blob(seed), p.read_bytes())
        self.assertFalse((self.games[0] / "droiddeck-pfxlinks.tsv").exists())
        self.assertTrue((self.games[1] / "pfx/drive_c/windows/system32/msvcp140.dll").is_symlink(), "only the launched prefix")

    def test_l_switch_off_waits_for_the_prefix_lock(self):
        import fcntl
        import threading
        import time
        self.relink_all()
        fd = os.open(self.games[0] / "pfx.lock", os.O_RDWR | os.O_CREAT, 0o644)
        fcntl.flock(fd, fcntl.LOCK_EX)  # revert-all working on this prefix
        released = []

        def release():
            time.sleep(0.5)
            released.append(time.monotonic())
            os.close(fd)

        t = threading.Thread(target=release)
        t.start()
        GAME_ENV["pfx_materialize"](str(self.games[0]), {"DD_PFX_LINKS": "0"}, links=self.links())
        done = time.monotonic()
        t.join()
        self.assertTrue(released and done >= released[0], "the launch must wait for the prefix lock")
        self.assertFalse((self.games[0] / "pfx/drive_c/windows/system32/msvcp140.dll").is_symlink())

    def test_l_switch_unset_still_changes_nothing(self):
        self.relink_all()
        GAME_ENV["pfx_materialize"](str(self.games[0]), {}, links=self.links())
        self.assertTrue((self.games[0] / "pfx/drive_c/windows/system32/d3d11.dll").is_symlink())


class SessionRevertAllWiringTest(unittest.TestCase):
    def test_m_session_reverts_all_at_start_only_with_the_switch_off_and_a_store(self):
        session = (BIN / "droiddeck-session").read_text()
        self.assertIn("droiddeck-pfxlinks revert-all", session)
        call = session.index("droiddeck-pfxlinks revert-all")
        block = session[session.rindex("\n  if ", 0, call):call]
        self.assertIn('"${DD_PFX_LINKS:-}" = 0', block)
        self.assertIn("droiddeck-pfxstore", block)
        self.assertIn(".droiddeck-x64", session[call - 600:call + 600])  # the x86-64 client's HOME store too
        self.assertIn("== prefix sharing off:", session)
        self.assertLess(call, session.index('step "starting the Steam client'))


class OtherVolumeTest(PfxLinksBase):
    """The store lives inside the app (removed with it); a Steam library on a card or another volume keeps real files: links there
    would dangle after an uninstall + reinstall (a signer change) and that library's games would lose their DLLs. A prefix an
    older build already linked there is made real at its next launch and stays real."""

    LIB2 = TwoLibrariesTest.LIB2

    def setUp(self):
        super().setUp()
        root = Path(self.tmp.name)
        self.lib2 = root / "card/steamapps/compatdata"
        saved, self.compat_root = self.compat_root, self.lib2
        self.other = self.make_prefix("2001", files=self.LIB2)
        self.compat_root = saved
        self.g = M["relink"].__globals__
        self.saved_volume = self.g.get("volume")
        self.saved_stat = os.stat

    def tearDown(self):
        self.card_mounted_elsewhere(False)
        super().tearDown()

    def card_mounted_elsewhere(self, on=True):
        """The card is another filesystem: its paths report another st_dev (the guest sees app-internal paths on one device)."""
        card = str(self.lib2.parents[1])
        real = self.saved_stat

        class Dev:
            def __init__(self, st):
                self._st = st

            def __getattr__(self, name):
                return 4242 if name == "st_dev" else getattr(self._st, name)

        def fake(path, *args, **kwargs):
            st = real(path, *args, **kwargs)
            if isinstance(path, (str, bytes, os.PathLike)) and os.fsdecode(os.path.abspath(path)).startswith(card):
                return Dev(st)
            return st

        M["os"].stat = fake if on else real

    def test_n_prefix_on_another_volume_is_never_linked(self):
        self.card_mounted_elsewhere()
        stats = M["relink"](str(self.other), str(self.store), server_running=lambda c: False)
        self.card_mounted_elsewhere(False)
        self.assertEqual(0, stats["linked"])
        for rel, (_, seed) in self.LIB2.items():
            p = self.other / "pfx" / rel
            self.assertFalse(p.is_symlink(), "linked across volumes: %s" % p)
            self.assertEqual(blob(seed), p.read_bytes())
        self.assertFalse((self.other / "droiddeck-pfxlinks.tsv").exists())
        self.relink_all()  # the app-internal library still links
        self.assertTrue((self.games[0] / "pfx/drive_c/windows/system32/msvcp140.dll").is_symlink())

    def test_n_prefix_linked_there_by_an_older_build_is_made_real_at_launch_and_stays_real(self):
        M["relink"](str(self.other), str(self.store), server_running=lambda c: False)  # older build: no volume check
        self.assertTrue((self.other / "pfx/drive_c/windows/system32/msvcp140.dll").is_symlink())
        self.card_mounted_elsewhere()
        M["materialize"](str(self.other), str(self.store), free_floor=0)
        M["relink"](str(self.other), str(self.store), server_running=lambda c: False)  # after the game
        self.card_mounted_elsewhere(False)
        for rel, (_, seed) in self.LIB2.items():
            p = self.other / "pfx" / rel
            self.assertFalse(p.is_symlink(), "still a link on the card: %s" % p)
            self.assertEqual(blob(seed), p.read_bytes())
        self.assertFalse((self.other / "droiddeck-pfxlinks.tsv").exists())

    def test_n_game_env_names_the_prefix_once(self):
        import contextlib
        import io
        mod = dict(M)
        mod["STORE"] = str(self.store)
        mod["relink"] = lambda compat, store: M["relink"](compat, store, server_running=lambda c: False)
        err = io.StringIO()
        self.card_mounted_elsewhere()
        with contextlib.redirect_stderr(err):
            GAME_ENV["pfx_materialize"](str(self.other), {"DD_PFX_LINKS": "1"}, links=mod)
            GAME_ENV["pfx_relink"](str(self.other), "/nonexistent/proton", {"DD_PFX_LINKS": "1"}, links=mod, detach=False)
        self.card_mounted_elsewhere(False)
        lines = [l for l in err.getvalue().splitlines() if "another volume" in l]
        self.assertEqual(1, len(lines), err.getvalue())
        self.assertIn(str(self.other), lines[0])
        self.assertIn("kept as real files", lines[0])


class MissingStoreFileTest(PfxLinksBase):
    """The store is gone (the app uninstalled and installed again) or lost a file while a prefix still links to it: the launch
    must never go on with a silent hole. The file comes back from the Proton's own copy (default_pfx, named in config_info,
    same sha256), else the link goes, config_info goes (Proton then re-runs update_builtin_libs at this launch and copies every
    missing Wine DLL) and a loud line names the file and the prefix."""

    REL = "drive_c/windows/system32/msvcp140.dll"

    def setUp(self):
        super().setUp()
        self.relink_all()
        self.compat = self.games[0]
        self.default_pfx = Path(self.tmp.name) / "Proton/files/share/default_pfx"

    def proton(self, data):
        p = self.default_pfx / self.REL
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
        lines = ["GE-Proton11-11", "/fonts", "/lib", "/steam", "1", "2", "3", str(self.default_pfx) + "/", "4", "False"]
        (self.compat / "config_info").write_text("\n".join(lines) + "\n")

    def lose_store_file(self):
        target = Path(os.readlink(self.compat / "pfx" / self.REL))
        os.chmod(target, 0o644)
        target.unlink()

    def test_o_missing_store_file_comes_back_from_the_protons_own_copy(self):
        self.proton(blob(b"msvcp"))
        self.lose_store_file()
        stats = M["materialize"](str(self.compat), str(self.store), free_floor=0)
        p = self.compat / "pfx" / self.REL
        self.assertFalse(p.is_symlink())
        self.assertEqual(blob(b"msvcp"), p.read_bytes())
        self.assertEqual(0o644, stat.S_IMODE(os.stat(p).st_mode))
        self.assertEqual(1, stats.get("restored"))
        self.assertTrue((self.compat / "config_info").exists(), "whole again: no Proton repair needed")

    def test_o_no_good_copy_removes_the_link_marks_proton_repair_and_says_so(self):
        import contextlib
        import io
        self.proton(blob(b"msvcp-other-build"))  # another Proton build's bytes: never used
        self.lose_store_file()
        mod = dict(M)
        mod["STORE"] = str(self.store)
        mod["materialize"] = lambda compat, store: M["materialize"](compat, store, free_floor=0)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            stats = GAME_ENV["pfx_materialize"](str(self.compat), {"DD_PFX_LINKS": "1"}, links=mod)
        p = self.compat / "pfx" / self.REL
        self.assertFalse(os.path.lexists(p), "a dangling link makes Proton skip the file ('builtin library was replaced')")
        self.assertFalse((self.compat / "config_info").exists(), "Proton must re-run update_builtin_libs")
        self.assertEqual([self.REL], stats.get("missing"))
        self.assertIn(self.REL, err.getvalue())
        self.assertIn(str(self.compat), err.getvalue())
        for rel, (kind, seed) in FILES.items():  # the rest made real as always
            if kind != "A" and rel != self.REL:
                self.assertEqual(blob(seed), (self.compat / "pfx" / rel).read_bytes())

    def test_o_revert_with_a_lost_store_file_still_ends_whole(self):
        self.proton(blob(b"msvcp"))
        self.lose_store_file()
        stats = M["revert"](str(self.compat), str(self.store))
        self.assertTrue(stats["whole"])
        self.assertEqual(blob(b"msvcp"), (self.compat / "pfx" / self.REL).read_bytes())
        self.assertFalse((self.compat / "droiddeck-pfxlinks.tsv").exists())
