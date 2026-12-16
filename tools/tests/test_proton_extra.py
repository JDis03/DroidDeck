import contextlib
import hashlib
import io
import os
from pathlib import Path
import runpy
import subprocess
import tarfile
import tempfile
import unittest
from unittest import mock

BIN = Path(__file__).resolve().parents[1] / "linuxfs/overlay/usr/local/bin"
EXTRA = runpy.run_path(str(BIN / "droiddeck-proton-extra"))
GLOBALS = EXTRA["pick_asset"].__globals__


def asset(name):
    return {"name": name, "browser_download_url": "https://github.com/o/r/releases/download/t/" + name}


def droiddeck_release(ver, prerelease=False, draft=False):
    stem = "DroidDeck-Proton-%s-aarch64" % ver
    return {"tag_name": "DroidDeck-Proton-" + ver, "prerelease": prerelease, "draft": draft,
            "assets": [asset(stem + ".build-info.json"), asset(stem + ".sha512sum"), asset(stem + ".tar.gz")]}


class ProtonExtraTest(unittest.TestCase):
    def test_sources_and_their_arm64_assets(self):
        self.assertEqual(list(EXTRA["SOURCES"]), ["ge", "cachyos", "droiddeck", "bionic"])
        repo, pattern = EXTRA["SOURCES"]["droiddeck"]
        self.assertEqual(repo, "Droid-Deck/DroidDeck-Proton")
        self.assertTrue(pattern.search("DroidDeck-Proton-11-7.5-aarch64.tar.gz"))
        self.assertTrue(pattern.search("DroidDeck-Proton-11-8-aarch64.tar.xz"))
        self.assertFalse(pattern.search("DroidDeck-Proton-11-7.5-aarch64.sha512sum"))
        self.assertFalse(pattern.search("DroidDeck-Proton-11-7.5-aarch64.build-info.json"))
        self.assertFalse(pattern.search("DroidDeck-Bionic-12.8-r3-aarch64.tar.xz"))
        repo, pattern = EXTRA["SOURCES"]["bionic"]
        self.assertEqual(repo, "Droid-Deck/DroidDeck-Proton")
        self.assertTrue(pattern.search("DroidDeck-Bionic-12.8-r3-aarch64.tar.xz"))
        self.assertFalse(pattern.search("DroidDeck-Proton-11-7.5-aarch64.tar.gz"))

    def test_bionic_takes_its_prerelease(self):
        stem = "DroidDeck-Bionic-12.8-r3-aarch64"
        releases = [{"tag_name": "DroidDeck-Bionic-12.8-r3", "prerelease": True, "draft": False,
                     "assets": [asset(stem + ".sha512sum"), asset(stem + ".tar.xz")]}, droiddeck_release("11-7.5")]
        with mock.patch.dict(GLOBALS, {"fetch_json": lambda url: releases}):
            self.assertEqual(EXTRA["pick_asset"]("bionic")[0], "DroidDeck-Bionic-12.8-r3")
            self.assertEqual(EXTRA["pick_asset"]("droiddeck")[0], "DroidDeck-Proton-11-7.5")

    def test_the_newest_full_release_with_its_sha512_file(self):
        releases = [droiddeck_release("11-8", prerelease=True), droiddeck_release("11-7.9", draft=True), droiddeck_release("11-7.5")]
        with mock.patch.dict(GLOBALS, {"fetch_json": lambda url: releases}):
            tag, url, sums = EXTRA["pick_asset"]("droiddeck")
        self.assertEqual(tag, "DroidDeck-Proton-11-7.5")
        self.assertTrue(url.endswith("/DroidDeck-Proton-11-7.5-aarch64.tar.gz"))
        self.assertTrue(sums.endswith("/DroidDeck-Proton-11-7.5-aarch64.sha512sum"))
        with mock.patch.dict(GLOBALS, {"fetch_json": lambda url: [droiddeck_release("11-8", prerelease=True)]}):
            self.assertEqual(EXTRA["pick_asset"]("droiddeck"), (None, None, None))

    def test_a_tagged_release_is_fetched_by_its_tag(self):
        asked = []
        with mock.patch.dict(GLOBALS, {"fetch_json": lambda url: asked.append(url) or droiddeck_release("11-7.5")}):
            tag, url, sums = EXTRA["release_asset"]("droiddeck", "DroidDeck-Proton-11-7.5")
        self.assertEqual(asked, ["https://api.github.com/repos/Droid-Deck/DroidDeck-Proton/releases/tags/DroidDeck-Proton-11-7.5"])
        self.assertTrue(url.endswith(".tar.gz") and sums.endswith(".sha512sum"))

    def test_a_ge_style_sha512_file_verifies_the_download(self):
        with tempfile.TemporaryDirectory() as tmp:
            tarball = Path(tmp) / "DroidDeck-Proton-11-7.5-aarch64.tar.gz"
            tarball.write_bytes(b"tarball")
            line = "%s  %s\n" % (hashlib.sha512(b"tarball").hexdigest(), tarball.name)

            class Reply(io.BytesIO):
                def __exit__(self, *exc):
                    return False

            with mock.patch.object(GLOBALS["urllib"].request, "urlopen", lambda req, timeout: Reply(line.encode())), \
                    contextlib.redirect_stdout(io.StringIO()) as said:
                EXTRA["verify"](str(tarball), "https://example/sums")
            self.assertIn("checksum ok", said.getvalue())
            self.assertTrue(tarball.exists())
            bad = "%s  %s\n" % ("0" * 128, tarball.name)
            with mock.patch.object(GLOBALS["urllib"].request, "urlopen", lambda req, timeout: Reply(bad.encode())), \
                    contextlib.redirect_stdout(io.StringIO()), self.assertRaises(SystemExit):
                EXTRA["verify"](str(tarball), "https://example/sums")
            self.assertFalse(tarball.exists())

    def test_a_top_folder_with_a_space_is_installed_under_its_own_name(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src" / "DroidDeck-Proton 11-7.5"
            (src / "files/bin").mkdir(parents=True)
            (src / "proton").write_text("#!/usr/bin/python3\n")
            (src / "toolmanifest.vdf").write_text('"manifest" { "commandline" "/proton %verb%" }')
            (src / "compatibilitytool.vdf").write_text(
                '"compatibilitytools" { "compat_tools" { "DroidDeck-Proton-11-7.5" { "install_path" "." '
                '"display_name" "DroidDeck-Proton 11-7.5" } } }')
            (src / "version").write_text("1791000000 DroidDeck-Proton-11-7.5\n")
            tarball = Path(tmp) / "DroidDeck-Proton-11-7.5-aarch64.tar.gz"
            with tarfile.open(tarball, "w:gz") as tar:
                tar.add(src, arcname=src.name)
            steam = Path(tmp) / "Steam"
            adopted = []
            real = subprocess.call
            fake = lambda args, **kw: adopted.append(args) or 0 if args[0] == "steam-compatibility" else real(args, **kw)
            # The free-space check reads the disk the test runs on (it failed on a PC with 3.7 GB free): a roomy disk here.
            roomy = mock.Mock(return_value=mock.Mock(total=64 << 30, used=0, free=64 << 30))
            with mock.patch.object(GLOBALS["subprocess"], "call", fake), contextlib.redirect_stdout(io.StringIO()) as said, \
                    mock.patch.object(GLOBALS["shutil"], "disk_usage", roomy):
                with mock.patch.object(GLOBALS["sys"], "argv", ["droiddeck-proton-extra", str(steam), str(tarball)]):
                    EXTRA["main"]()
            tools = steam / "compatibilitytools.d"
            self.assertEqual(sorted(os.listdir(tools)), [".droiddeck-download", "DroidDeck-Proton 11-7.5"])
            self.assertTrue((tools / "DroidDeck-Proton 11-7.5" / "toolmanifest.vdf").is_file())
            self.assertEqual(adopted, [["steam-compatibility", str(steam)]])
            self.assertIn("droiddeck-proton-extra: installed DroidDeck-Proton 11-7.5\n", said.getvalue())
            self.assertEqual(EXTRA["installed"](str(tools)), ["DroidDeck-Proton 11-7.5"])

    # a player log (vivo MT8799, ~100 KB/s): 'curl: (56) Recv failure: Software caused connection abort' after 2.5 MB of 596.5 MB,
    # then 'download failed (curl 56)' and the install was given up until a later session; curl's --retry does not cover 56.
    def _stub_curl(self, tmp, codes):
        """A curl on PATH that appends 1000 bytes to its -o file (only when given '-C -') and exits with the next of [codes]."""
        state = Path(tmp) / "calls"
        script = Path(tmp) / "bin" / "curl"
        script.parent.mkdir()
        script.write_text("#!/bin/sh\n"
                          "n=$(cat %s 2>/dev/null || echo 0); echo $((n + 1)) > %s\n"
                          "out=; resume=; prev=\n"
                          "for a in \"$@\"; do [ \"$prev\" = -o ] && out=$a; [ \"$prev\" = -C ] && [ \"$a\" = - ] && resume=1; prev=$a; done\n"
                          "codes='%s'; set -- $codes; shift $n; rc=${1:-0}\n"
                          "[ \"$rc\" = grow0 ] && exit 56\n"
                          "[ -n \"$resume\" ] && head -c 1000 /dev/zero >> \"$out\"\n"
                          "exit $rc\n" % (state, state, " ".join(codes)))
        script.chmod(0o755)
        return state, {"PATH": "%s:%s" % (script.parent, os.environ.get("PATH", ""))}

    def test_a_dropped_connection_resumes_until_the_file_is_complete(self):
        with tempfile.TemporaryDirectory() as tmp:
            state, env = self._stub_curl(tmp, ["56", "56", "0"])
            out = Path(tmp) / "DroidDeck-Proton-11-11.10-aarch64.tar.gz"
            with mock.patch.dict(os.environ, env), mock.patch.dict(GLOBALS, {"_nap": lambda s: None}), \
                    contextlib.redirect_stdout(io.StringIO()) as said:
                try:
                    EXTRA["download"]("https://example.invalid/x.tar.gz", str(out))
                except SystemExit as e:
                    self.fail("gave up after curl 56: %s (calls %s)" % (e, state.read_text().strip()))
            calls = int(state.read_text())
            print("dropped-connection: curl calls %d, file %d bytes" % (calls, out.stat().st_size))
            self.assertEqual(calls, 3)
            self.assertEqual(out.stat().st_size, 3000)
            self.assertIn("interrupted (curl 56)", said.getvalue())

    def test_no_growth_three_times_or_a_hard_error_gives_up(self):
        with tempfile.TemporaryDirectory() as tmp:
            state, env = self._stub_curl(tmp, ["grow0"] * 10)
            with mock.patch.dict(os.environ, env), mock.patch.dict(GLOBALS, {"_nap": lambda s: None}), \
                    contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as stop:
                    EXTRA["download"]("https://example.invalid/x.tar.gz", str(Path(tmp) / "a.tar.gz"))
            print("no-growth: curl calls %s" % state.read_text().strip())
            self.assertEqual(int(state.read_text()), 3, "3 tries in a row without growth")
            self.assertIn("curl 56", str(stop.exception))
        with tempfile.TemporaryDirectory() as tmp:
            state, env = self._stub_curl(tmp, ["22", "0"])
            with mock.patch.dict(os.environ, env), mock.patch.dict(GLOBALS, {"_nap": lambda s: None}), \
                    contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit):
                    EXTRA["download"]("https://example.invalid/x.tar.gz", str(Path(tmp) / "b.tar.gz"))
            self.assertEqual(int(state.read_text()), 1, "HTTP errors (curl 22) are not retried here")


if __name__ == "__main__":
    unittest.main()
