"""H101 (log T029, log T035, Brotato): every launch aborted 4 s in, in Proton's own prefix setup. Proton's migrate_user_paths
(Valve proton, `def migrate_user_paths`; DroidDeck-Proton 11-11.10 line 1203) moves the old XP-style user folders of a prefix
('Local Settings/Application Data', 'Application Data', 'My Documents' under drive_c/users/steamuser) into AppData/Documents
and then renames each one to '<name> BACKUP'. When an earlier move already left a non-empty '<name> BACKUP' and '<name>' is a
real folder again, the rename fails with "[Errno 39] Directory not empty" and the game never starts. droiddeck-game-env runs
before every Proton launch: it moves the stale BACKUP aside to '<name> BACKUP <time>' (nothing is deleted; saves can be in either
folder) and says so in one line, so Proton's rename succeeds."""
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
USER = "pfx/drive_c/users/steamuser"
OLD_PATHS = ("Local Settings/Application Data", "Application Data", "My Documents")

# The rename step of Proton's migrate_user_paths, as a stand-in for Proton: for each XP-style folder that is a real folder
# (not Proton's symlink), rename it to '<name> BACKUP'. An OSError ends it like Proton's traceback ends the launch.
FAKE_PROTON = r'''#!%s
import os, sys
user = os.path.join(os.environ["STEAM_COMPAT_DATA_PATH"], "pfx/drive_c/users/steamuser")
for name in ("Local Settings/Application Data", "Application Data", "My Documents"):
    old = os.path.join(user, name)
    if os.path.lexists(old) and not os.path.islink(old):
        os.rename(old, old + " BACKUP")
print("game started")
''' % sys.executable


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def ml_5tx2_prefix(compat):
    """log T029's prefix 1942280: a real 'Application Data' again (the game's Godot save) next to a full 'Application Data
    BACKUP' an earlier move left; the other two old folders are Proton's symlinks, as after a good migration."""
    user = compat / USER
    write(user / "AppData/Roaming/Godot/app_userdata/Brotato/save.json", "roaming save")
    write(user / "Application Data/Godot/app_userdata/Brotato/save.json", "newer save")
    write(user / "Application Data BACKUP/Godot/app_userdata/Brotato/save.json", "older save")
    (user / "AppData/Local").mkdir(parents=True)
    (user / "Documents").mkdir(parents=True)
    (user / "Local Settings").mkdir(parents=True)
    os.symlink("../AppData/Local", user / "Local Settings/Application Data")
    os.symlink("./Documents", user / "My Documents")
    return user


def snapshot(root):
    found = {}
    for here, dirs, files in os.walk(root):
        for name in dirs + files:
            path = os.path.join(here, name)
            rel = os.path.relpath(path, root)
            if os.path.islink(path):
                found[rel] = "link:" + os.readlink(path)
            elif os.path.isfile(path):
                found[rel] = "file:" + Path(path).read_text()
            else:
                found[rel] = "dir"
    return found


class StaleBackupTest(unittest.TestCase):
    def launch(self, compat, verb, home):
        proton = Path(home) / "proton"
        proton.write_text(FAKE_PROTON)
        proton.chmod(0o755)
        exe = Path(home) / "game/Brotato.exe"
        write(exe, "MZ")
        env = {**os.environ, "HOME": home, "STEAM_COMPAT_DATA_PATH": str(compat)}
        env.pop("DD_DEBUG_DIR", None)
        return subprocess.run([sys.executable, str(BIN / "droiddeck-game-env"), str(proton), verb, str(exe)],
                              env=env, text=True, capture_output=True, timeout=60)

    def test_ml_5tx2_layout_leaves_protons_rename_target_free_and_the_game_starts(self):
        for verb in ("waitforexitandrun", "run"):
            with self.subTest(verb=verb), tempfile.TemporaryDirectory() as home:
                compat = Path(home) / "compatdata/1942280"
                user = ml_5tx2_prefix(compat)
                result = self.launch(compat, verb, home)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("game started", result.stdout)
                moved = [p for p in os.listdir(user) if p.startswith("Application Data BACKUP ")]
                self.assertEqual(len(moved), 1, os.listdir(user))
                self.assertEqual((user / moved[0] / "Godot/app_userdata/Brotato/save.json").read_text(), "older save")
                # Proton's own rename made the new BACKUP from the real folder: both saves are still there.
                self.assertEqual((user / "Application Data BACKUP/Godot/app_userdata/Brotato/save.json").read_text(),
                                 "newer save")
                self.assertEqual((user / "AppData/Roaming/Godot/app_userdata/Brotato/save.json").read_text(), "roaming save")
                lines = [line for line in result.stderr.splitlines() if "BACKUP" in line]
                self.assertEqual(len(lines), 1, result.stderr)
                self.assertIn("'Application Data BACKUP' -> '%s'" % moved[0], lines[0])
                self.assertIn("nothing deleted", lines[0])

    def test_the_repair_alone_frees_the_target_and_keeps_every_file(self):
        with tempfile.TemporaryDirectory() as home:
            compat = Path(home) / "compatdata/1942280"
            user = ml_5tx2_prefix(compat)
            before = snapshot(user)
            line = MODULE["free_user_path_backups"]({"STEAM_COMPAT_DATA_PATH": str(compat)}, stamp="20261108-122142")
            self.assertFalse(os.path.lexists(user / "Application Data BACKUP"))
            after = snapshot(user)
            renamed = {k.replace("Application Data BACKUP 20261108-122142", "Application Data BACKUP", 1): v
                       for k, v in after.items()}
            self.assertEqual(renamed, before)
            self.assertIn("Application Data BACKUP 20261108-122142", line)

    def test_every_path_proton_moves_is_covered(self):
        with tempfile.TemporaryDirectory() as home:
            compat = Path(home) / "compatdata/42"
            user = compat / USER
            for name in OLD_PATHS:
                write(user / name / "a.txt", "real " + name)
                write(user / (name + " BACKUP") / "b.txt", "backup " + name)
            line = MODULE["free_user_path_backups"]({"STEAM_COMPAT_DATA_PATH": str(compat)}, stamp="T")
            for name in OLD_PATHS:
                self.assertFalse(os.path.lexists(user / (name + " BACKUP")), name)
                self.assertEqual((user / (name + " BACKUP T") / "b.txt").read_text(), "backup " + name)
                self.assertEqual((user / name / "a.txt").read_text(), "real " + name)
                self.assertIn("'%s BACKUP'" % os.path.basename(name), line)
            self.assertEqual(line.count("\n"), 0)

    def test_a_taken_aside_name_is_never_overwritten(self):
        with tempfile.TemporaryDirectory() as home:
            compat = Path(home) / "compatdata/42"
            user = compat / USER
            write(user / "Application Data/a.txt", "real")
            write(user / "Application Data BACKUP/b.txt", "second")
            write(user / "Application Data BACKUP T/b.txt", "first")
            MODULE["free_user_path_backups"]({"STEAM_COMPAT_DATA_PATH": str(compat)}, stamp="T")
            self.assertEqual((user / "Application Data BACKUP T/b.txt").read_text(), "first")
            self.assertEqual((user / "Application Data BACKUP T-2/b.txt").read_text(), "second")
            self.assertFalse(os.path.lexists(user / "Application Data BACKUP"))

    def test_a_backup_that_is_a_file_or_link_also_blocks_the_rename_and_is_moved_aside(self):
        with tempfile.TemporaryDirectory() as home:
            compat = Path(home) / "compatdata/42"
            user = compat / USER
            write(user / "Application Data/a.txt", "real")
            write(user / "My Documents/a.txt", "real")
            write(user / "Application Data BACKUP", "a file")
            os.symlink("Documents", user / "My Documents BACKUP")
            MODULE["free_user_path_backups"]({"STEAM_COMPAT_DATA_PATH": str(compat)}, stamp="T")
            self.assertEqual((user / "Application Data BACKUP T").read_text(), "a file")
            self.assertEqual(os.readlink(user / "My Documents BACKUP T"), "Documents")


class NormalPrefixTest(unittest.TestCase):
    def check_untouched(self, user, compat):
        before = snapshot(user)
        line = MODULE["free_user_path_backups"]({"STEAM_COMPAT_DATA_PATH": str(compat)}, stamp="T")
        self.assertEqual(snapshot(user), before)
        self.assertIsNone(line)

    def test_a_migrated_prefix_with_a_full_backup_is_left_alone(self):
        # Proton's symlinks in place: it renames nothing, so a full BACKUP is just the old data and stays put.
        with tempfile.TemporaryDirectory() as home:
            compat = Path(home) / "compatdata/42"
            user = compat / USER
            write(user / "AppData/Roaming/x.txt", "x")
            (user / "AppData/Local").mkdir(parents=True)
            (user / "Documents").mkdir(parents=True)
            (user / "Local Settings").mkdir(parents=True)
            os.symlink("../AppData/Local", user / "Local Settings/Application Data")
            os.symlink("./AppData/Roaming", user / "Application Data")
            os.symlink("./Documents", user / "My Documents")
            write(user / "Application Data BACKUP/old.txt", "old")
            self.check_untouched(user, compat)

    def test_a_first_migration_without_a_backup_is_left_to_proton(self):
        with tempfile.TemporaryDirectory() as home:
            compat = Path(home) / "compatdata/42"
            user = compat / USER
            write(user / "Application Data/a.txt", "real")
            self.check_untouched(user, compat)

    def test_an_empty_backup_folder_is_left_alone(self):
        # rename() replaces an empty folder, so Proton's move works and nothing needs doing.
        with tempfile.TemporaryDirectory() as home:
            compat = Path(home) / "compatdata/42"
            user = compat / USER
            write(user / "Application Data/a.txt", "real")
            (user / "Application Data BACKUP").mkdir()
            self.check_untouched(user, compat)

    def test_no_prefix_or_no_compat_path_does_nothing(self):
        with tempfile.TemporaryDirectory() as home:
            self.assertIsNone(MODULE["free_user_path_backups"]({}, stamp="T"))
            self.assertIsNone(MODULE["free_user_path_backups"](
                {"STEAM_COMPAT_DATA_PATH": os.path.join(home, "compatdata/7")}, stamp="T"))
            self.assertEqual(os.listdir(home), [])


if __name__ == "__main__":
    unittest.main()
