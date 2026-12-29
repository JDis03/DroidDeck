"""tools/gamescope/unpack.sh takes gamescope and its Vulkan layer from the pinned APK and refuses any other bytes."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[2]
FILES = {"usr/local/bin/gamescope": b"gamescope", "usr/lib/libVkLayer_FROG_gamescope_wsi_aarch64.so": b"layer"}


class UnpackTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        shutil.copy(ROOT / "tools/gamescope/unpack.sh", self.tmp)
        sums = [hashlib.sha256(data).hexdigest() for data in FILES.values()]
        (self.tmp / "release.env").write_text("GAMESCOPE_SHA256=%s\nGAMESCOPE_LAYER_SHA256=%s\n" % tuple(sums))
        self.out = self.tmp / "linuxfs"
        self.out.mkdir()

    def unpack(self, files):
        apk = self.tmp / "app.apk"
        with ZipFile(apk, "w") as package:
            for name, data in files.items():
                package.writestr("assets/linuxfs/" + name, data)
        return subprocess.run(["bash", str(self.tmp / "unpack.sh"), str(apk), str(self.out)], capture_output=True, text=True)

    def found(self):
        return {str(path.relative_to(self.out)): path.read_bytes() for path in self.out.rglob("*") if path.is_file()}

    def test_the_two_files_are_put_in_place(self):
        self.assertEqual(self.unpack(FILES).returncode, 0)
        self.assertEqual(self.found(), FILES)
        self.assertTrue(os.access(self.out / "usr/local/bin/gamescope", os.X_OK))

    def test_other_bytes_or_a_missing_file_stop_the_build(self):
        for name in FILES:
            for files in ({**FILES, name: b"other"}, {other: data for other, data in FILES.items() if other != name}):
                with self.subTest(name, missing=name not in files):
                    done = self.unpack(files)
                    self.assertNotEqual(done.returncode, 0)
                    self.assertIn(name, done.stderr)
                    self.assertNotIn(name, self.found())
                    shutil.rmtree(self.out)
                    self.out.mkdir()

    def test_every_consumer_reads_the_pins_that_exist(self):
        pins = (ROOT / "tools/gamescope/release.env").read_text()
        for name in ("tools/build_local.sh", "tools/components/recipes/runtime.sh", "tools/gamescope/unpack.sh", "tools/prepare_windows_runtime.py"):
            text = (ROOT / name).read_text()
            for pin in ("GAMESCOPE_APK_URL", "GAMESCOPE_APK_SHA256", "GAMESCOPE_SHA256", "GAMESCOPE_LAYER_SHA256"):
                self.assertIn("\n%s=" % pin, pins)
            self.assertNotIn("GAMESCOPE_TAG", text)
            self.assertNotIn("GAMESCOPE_REPO", text)


if __name__ == "__main__":
    unittest.main()
