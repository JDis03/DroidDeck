"""STORAGE-LOW (11-21): a full /data broke game starts on a G925 tablet (FEX 'Unhandled non-JIT atomic' and
'Exception 0x80000002 at libc memcpy' = a mapped page the full disk cannot back; 3 ER + 1 RE8 of 7 starts, 400 MB free) with no line
saying the storage was the cause. Every launch now prints one line when the data storage has under 2 GiB free; nothing above it."""
from pathlib import Path
import runpy
import unittest

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
GE = runpy.run_path(str(BIN / "droiddeck-game-env"))


class FakeStat:
    def __init__(self, free_bytes, total_bytes=900 << 30, frsize=4096):
        self.f_frsize = frsize
        self.f_bavail = free_bytes // frsize
        self.f_blocks = total_bytes // frsize


class StorageLowLineTest(unittest.TestCase):
    def line(self, free):
        return GE["storage_low_line"]("/", statvfs=lambda p: FakeStat(free))

    def test_under_2_gib_names_the_free_space_and_what_it_breaks(self):
        line = self.line(400 << 20)
        self.assertIn("storage: 400 MB free", line)
        self.assertIn("under 2 GB", line)
        self.assertIn("free some space", line)

    def test_2_gib_or_more_prints_nothing(self):
        self.assertIsNone(self.line(2 << 30))
        self.assertIsNone(self.line(80 << 30))

    def test_a_failed_statvfs_never_stops_the_launch(self):
        def boom(p):
            raise OSError(5, "EIO")
        self.assertIsNone(GE["storage_low_line"]("/", statvfs=boom))


if __name__ == "__main__":
    unittest.main()
