"""droiddeck-proton-extra takes DroidDeck's own files from its GitLab when its GitHub does not answer (2026-12-28: every
Droid-Deck repository on GitHub became 404)."""
import hashlib
import io
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest import mock
import urllib.error

EXTRA = runpy.run_path(str(Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin/droiddeck-proton-extra"))
GLOBALS = EXTRA["download"].__globals__
FILE = "https://github.com/Droid-Deck/DroidDeck-Proton/releases/download/t/p.tar.gz"
BACKUP = "https://gitlab.com/api/v4/projects/droiddeck%2FDroidDeck-Proton/packages/generic/release-files/t/p.tar.gz"
LISTS = "https://gitlab.com/droiddeck/DroidDeck-CI/-/raw/main/releases/DroidDeck-Proton/"


class ProtonExtraBackupTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.path = str(Path(self.dir.name) / "p.tar.gz")
        self.asked = []

    def answer(self, pages):
        def urlopen(request, timeout=None):
            self.asked.append(request.full_url)
            if request.full_url not in pages:
                raise urllib.error.HTTPError(request.full_url, 404, "Not Found", {}, None)
            return io.BytesIO(pages[request.full_url])
        return mock.patch("urllib.request.urlopen", urlopen)

    def test_only_droiddecks_own_addresses_have_a_backup(self):
        api = "https://api.github.com/repos/Droid-Deck/DroidDeck-Proton/releases"
        self.assertEqual(EXTRA["with_backup"](FILE), [FILE, BACKUP])
        self.assertEqual(EXTRA["with_backup"](api + "/tags/t")[1], LISTS + "tags/t.json")
        self.assertEqual(EXTRA["with_backup"](api + "?per_page=15")[1], LISTS + "all.json")
        other = "https://api.github.com/repos/CachyOS/proton-cachyos/releases?per_page=15"
        self.assertEqual(EXTRA["with_backup"](other), [other])

    def test_a_release_lookup_falls_back_and_reports_githubs_error_when_both_fail(self):
        api = "https://api.github.com/repos/Droid-Deck/DroidDeck-Proton/releases/tags/t"
        with self.answer({LISTS + "tags/t.json": b'{"tag_name": "t"}'}):
            self.assertEqual(EXTRA["fetch_json"](api), {"tag_name": "t"})
        with self.answer({}), self.assertRaises(urllib.error.HTTPError) as error:
            EXTRA["fetch_json"](api)
        self.assertEqual(error.exception.url, api)

    def test_a_download_falls_back_and_its_checksum_comes_from_the_backup_too(self):
        def curl(command):
            self.asked.append(command[-1])
            if command[-1] == FILE:
                return 22
            Path(self.path).write_bytes(b"proton")
            return 0
        with mock.patch.object(GLOBALS["subprocess"], "call", curl):
            EXTRA["download"](FILE, self.path)
        self.assertEqual(self.asked, [FILE, BACKUP])
        sums = FILE.replace(".tar.gz", ".sha512sum")
        good = hashlib.sha512(b"proton").hexdigest().encode() + b"  p.tar.gz"
        with self.answer({BACKUP.replace(".tar.gz", ".sha512sum"): good}):
            EXTRA["verify"](self.path, sums)
        with self.answer({BACKUP.replace(".tar.gz", ".sha512sum"): b"0" * 128}), self.assertRaises(SystemExit):
            EXTRA["verify"](self.path, sums)
        self.assertFalse(Path(self.path).exists())


if __name__ == "__main__":
    unittest.main()
