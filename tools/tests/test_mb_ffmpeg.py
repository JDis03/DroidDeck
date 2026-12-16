"""MaliBridge's FFmpeg n7.1.1 libs patched into a proton-cachyos tool at launch (FIXES ledger 509): sha-gated, reversible."""
import contextlib
import hashlib
import io
import json
import os
import runpy
import tempfile
import unittest
from pathlib import Path
from unittest import mock

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
MODULE = runpy.run_path(str(BIN / "droiddeck-game-env"))
LIBDIR = "files/lib/aarch64-linux-gnu"
NAMES = ["libavcodec.so.61.19.101", "libavformat.so.61.7.100", "libavfilter.so.10.4.100", "libavutil.so.59.39.100",
         "libswresample.so.5.3.100"]
STOCK = {name: b"cachyos " + name.encode() for name in NAMES[:2]}   # cachyos ships only avcodec + avformat in files/lib
OURS = {name: b"malibridge " + name.encode() for name in NAMES}


def sha(data):
    return hashlib.sha256(data).hexdigest()


class MbFfmpegTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.ship = self.root / "ship"
        self.ship.mkdir()
        for name, data in OURS.items():
            (self.ship / name).write_bytes(data)
        self.libs = {name: sha(data) for name, data in OURS.items()}
        self.known = {sha(STOCK[NAMES[0]])}
        patcher = mock.patch.dict(MODULE["mb_ffmpeg_patch"].__globals__, {
            "MB_FFMPEG_DIR": str(self.ship), "MB_FFMPEG_LIBS": self.libs, "MB_FFMPEG_CACHYOS_AVCODEC": self.known})
        patcher.start()
        self.addCleanup(patcher.stop)
        self.compat = self.root / "compat"
        (self.compat / "gstreamer-1.0").mkdir(parents=True)
        (self.compat / "gstreamer-1.0/registry.aarch64.bin").write_bytes(b"old registry")
        self.env = {"STEAM_COMPAT_DATA_PATH": str(self.compat)}

    def tool(self, name="proton-cachyos-10.0-20260425-slr-arm64", stock=None, gst=True):
        tool = self.root / "tools" / name
        (tool / LIBDIR / "gstreamer-1.0").mkdir(parents=True)
        (tool / "proton").write_text("#!/usr/bin/python3\n")
        for lib, data in (STOCK if stock is None else stock).items():
            (tool / LIBDIR / lib).write_bytes(data)
            soname = lib.rsplit(".", 2)[0]
            os.symlink(lib, tool / LIBDIR / soname)
        if gst:
            (tool / LIBDIR / "gstreamer-1.0/libgstlibav.so").write_bytes(b"gst-libav")
        return tool

    def launch(self, tool):
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            line = MODULE["mb_ffmpeg_patch"]([str(tool / "proton"), "waitforexitandrun", "Z:\\g.exe"], self.env)
        return line, err.getvalue()

    def snapshot(self, tool):
        out = {}
        for path in sorted(tool.rglob("*")):
            if path.is_file() and not path.is_symlink():
                out[str(path.relative_to(tool))] = (path.stat().st_mtime_ns, path.stat().st_ino)
        out["compat"] = sorted((str(p.relative_to(self.compat)), p.stat().st_mtime_ns) for p in self.compat.rglob("*"))
        return out

    def test_1_known_cachyos_is_patched_originals_kept_marker_written_registry_deleted(self):
        tool = self.tool()
        line, _ = self.launch(tool)
        for name, data in OURS.items():
            self.assertEqual(data, (tool / LIBDIR / name).read_bytes(), name)
            self.assertTrue((tool / LIBDIR / name.rsplit(".", 2)[0]).exists(), "soname link " + name)
        for name, data in STOCK.items():
            self.assertEqual(data, (tool / LIBDIR / (name + ".mb-orig")).read_bytes())
        marker = json.loads((tool / "files/lib/.malibridge-ffmpeg").read_text())
        self.assertEqual({name: sha(data) for name, data in OURS.items()},
                         {f["path"].rsplit("/", 1)[1]: f["ours"] for f in marker["files"]})
        self.assertIn("MaliBridge FFmpeg", line)
        self.assertFalse((self.compat / "gstreamer-1.0/registry.aarch64.bin").exists())

    def test_2_second_launch_writes_nothing(self):
        tool = self.tool()
        self.launch(tool)
        before = self.snapshot(tool)
        line, _ = self.launch(tool)
        self.assertEqual(before, self.snapshot(tool))
        self.assertIsNone(line)

    def test_3_unknown_shas_a_cachyos_update_is_untouched_with_one_log_line(self):
        tool = self.tool(stock={NAMES[0]: b"a newer cachyos libavcodec", NAMES[1]: b"a newer avformat"})
        before = self.snapshot(tool)
        line, _ = self.launch(tool)
        self.assertEqual(before, self.snapshot(tool))
        self.assertIn("not patched", line)
        self.assertIn(sha(b"a newer cachyos libavcodec")[:16], line)
        self.assertEqual(1, len(line.splitlines()))

    def test_4_droiddeck_proton_and_valve_dirs_untouched(self):
        for name in ("DroidDeck-Proton 11-11.10", "Proton 10.0"):
            tool = self.tool(name, gst=False)
            before = self.snapshot(tool)
            line, err = self.launch(tool)
            self.assertEqual(before, self.snapshot(tool), name)
            self.assertIsNone(line)
            self.assertEqual("", err)

    def test_5_revert_puts_originals_back_and_removes_the_marker(self):
        tool = self.tool()
        self.launch(tool)
        line = MODULE["mb_ffmpeg_revert"](str(tool))
        self.assertIn("restored", line)
        for name, data in STOCK.items():
            self.assertEqual(data, (tool / LIBDIR / name).read_bytes())
            self.assertFalse((tool / LIBDIR / (name + ".mb-orig")).exists())
        for name in NAMES[2:]:  # files cachyos did not have are gone again, with their soname links
            self.assertFalse((tool / LIBDIR / name).exists())
            self.assertFalse((tool / LIBDIR / name.rsplit(".", 2)[0]).is_symlink())
        self.assertFalse((tool / "files/lib/.malibridge-ffmpeg").exists())
        # a restore by the player stays restored: the next launch does not patch it again
        again, _ = self.launch(tool)
        self.assertEqual(STOCK[NAMES[0]], (tool / LIBDIR / NAMES[0]).read_bytes())
        self.assertIsNone(again)
        self.assertIsNone(MODULE["mb_ffmpeg_revert"](str(tool)))  # nothing left to restore

    def test_6_a_damaged_shipped_lib_patches_nothing(self):
        tool = self.tool()
        (self.ship / NAMES[3]).write_bytes(b"damaged")
        before = self.snapshot(tool)
        line, _ = self.launch(tool)
        self.assertEqual(before, self.snapshot(tool))
        self.assertIn("damaged", line)
        os.remove(self.ship / NAMES[3])  # missing, not just damaged
        line, _ = self.launch(tool)
        self.assertEqual(before, self.snapshot(tool))
        self.assertIn("missing", line)

    def test_a_crash_half_way_is_finished_by_the_next_launch(self):
        tool = self.tool()
        self.launch(tool)
        os.remove(tool / "files/lib/.malibridge-ffmpeg")  # killed before the marker was written
        (tool / LIBDIR / NAMES[2]).unlink()
        line, _ = self.launch(tool)
        self.assertEqual(OURS[NAMES[2]], (tool / LIBDIR / NAMES[2]).read_bytes())
        self.assertEqual(STOCK[NAMES[0]], (tool / LIBDIR / (NAMES[0] + ".mb-orig")).read_bytes())
        self.assertTrue((tool / "files/lib/.malibridge-ffmpeg").exists())

    def test_the_libs_in_the_repo_are_the_shipped_manifest_byte_for_byte(self):
        """git once normalised the line ends of these binaries (CRLF warning): a changed byte makes the launcher refuse to patch."""
        shipped = BIN.parent / "lib/mb-ffmpeg"
        real = runpy.run_path(str(BIN / "droiddeck-game-env"))
        self.assertEqual(set(real["MB_FFMPEG_LIBS"]), {p.name for p in shipped.iterdir()})
        for name, want in real["MB_FFMPEG_LIBS"].items():
            self.assertEqual(want, sha((shipped / name).read_bytes()), name)
        self.assertTrue((BIN.parent / "share/licenses/mb-ffmpeg/NOTICE").read_text().startswith("NOTICE: FFmpeg"))
        self.assertEqual((BIN.parent / "share/licenses/mb-ffmpeg/NOTICE").read_bytes(),
                         (BIN.parents[5] / "app/src/main/assets/licenses/ffmpeg/NOTICE").read_bytes())


if __name__ == "__main__":
    unittest.main()
