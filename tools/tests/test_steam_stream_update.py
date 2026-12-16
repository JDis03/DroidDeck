"""droiddeck-steam-pending: a Steam client update Steam downloaded is installed in small steps, with Steam's own
bookkeeping, before Steam starts on a low-RAM phone (a player log: Steam's updater grew the app by ~0.84 GB while it
unpacked and Android's low-memory killer closed the app).

The format checks run against Steam's real files when STEAM_REAL_ROOT names a Steam folder whose package/ holds the
installed manifest's packages (on the PC: ~/.local/share/Steam); the rest use small packages made here."""
import hashlib
import calendar
import io
import lzma
import os
import shutil
import stat
import struct
import subprocess
import tempfile
import unittest
import zipfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "..", "linuxfs", "overlay", "usr", "local", "bin", "droiddeck-steam-pending")
SESSION = os.path.join(HERE, "..", "linuxfs", "overlay", "usr", "local", "bin", "droiddeck-session")
NAME = "steam_client_steamdeck_publicbeta_linuxarm64"
OSVER = "OSVER=-184\nVERSION=3\n"


def make_zip(members):
    """members: list of (name, data or None for a directory, 'link' for a symlink with data = target)."""
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
        for m in members:
            name, data = m[0], m[1]
            info = zipfile.ZipInfo(name, date_time=(2026, 11, 2, 15, 17, 4))
            if data is None:
                info.external_attr = (stat.S_IFDIR | 0o755) << 16
                z.writestr(info, b"")
            elif len(m) > 2 and m[2] == "link":
                info.external_attr = (stat.S_IFLNK | 0o777) << 16
                z.writestr(info, data)
            else:
                info.external_attr = (stat.S_IFREG | (0o755 if name.endswith(".sh") else 0o644)) << 16
                z.writestr(info, data)
    return buf.getvalue()


def make_vz(zipdata):
    alone = lzma.compress(zipdata, format=lzma.FORMAT_ALONE)
    return (b"VZa" + b"\x01\x02\x03\x04" + alone[:5] + alone[13:] +
            struct.pack("<II", zlib.crc32(zipdata), len(zipdata)) + b"zv")


def steam_line(info):
    path = info.filename.replace("\\", "/")
    mt = calendar.timegm(info.date_time + (0, 0, 0)) + 28800
    if path.endswith("/"):
        return path, "%s,-1;%d;0" % (path, mt)
    size = -2 if stat.S_ISLNK(info.external_attr >> 16) else info.file_size
    return path, "%s,%d;%d;%d" % (path, size, mt, info.CRC)


def steam_installed(zips):
    """Steam's .installed for these zips (format read from Steam's own file on the PC; see test_real_installed)."""
    files = {}
    for data in zips:
        for info in zipfile.ZipFile(io.BytesIO(data)).infolist():
            p, l = steam_line(info)
            files[p] = l
    body = ("".join(files[p] + "\n" for p in sorted(files, key=str.upper)) + OSVER).encode()
    return body + b"SHA1=" + hashlib.sha1(body).hexdigest().upper().encode() + b"\n"


class Root:
    def __init__(self, tmp):
        self.root = os.path.join(tmp, "Steam")
        self.pkg = os.path.join(self.root, "package")
        os.makedirs(self.pkg)

    def manifest(self, version, blocks):
        """blocks: list of (block, zipdata, vz?) -> manifest text, and the package files are put in package/."""
        out = ['"linuxarm64"\n{\n\t"version"\t\t"%s"\n' % version]
        for block, data, vz in blocks:
            zsum = hashlib.sha1(data).hexdigest()
            zname = "%s.zip.%s" % (block, zsum)
            out.append('\t"%s"\n\t{\n\t\t"file"\t\t"%s"\n\t\t"size"\t\t"%d"\n\t\t"sha2"\t\t"%s"\n'
                       % (block, zname, len(data), hashlib.sha256(data).hexdigest()))
            if vz:
                v = make_vz(data)
                vname = "%s.zip.vz.%s_%d" % (block, hashlib.sha1(v).hexdigest(), len(v))
                out.append('\t\t"zipvz"\t\t"%s"\n\t\t"sha2vz"\t\t"%s"\n' % (vname, hashlib.sha256(v).hexdigest()))
                open(os.path.join(self.pkg, vname), "wb").write(v)
            else:
                open(os.path.join(self.pkg, zname), "wb").write(data)
            out.append("\t}\n")
        out.append('\t"kvsignatures"\n\t{\n\t\t"version"\t\t"x"\n\t}\n}\n')
        return "".join(out)

    def unpack(self, zips):
        for data in zips:
            z = zipfile.ZipFile(io.BytesIO(data))
            for info in z.infolist():
                path = os.path.join(self.root, info.filename.replace("\\", "/"))
                if info.filename.endswith("/"):
                    os.makedirs(path, exist_ok=True)
                    continue
                os.makedirs(os.path.dirname(path), exist_ok=True)
                if stat.S_ISLNK(info.external_attr >> 16):
                    if os.path.lexists(path):
                        os.unlink(path)
                    os.symlink(z.read(info).decode(), path)
                else:
                    open(path, "wb").write(z.read(info))

    def read(self, rel):
        return open(os.path.join(self.root, rel), "rb").read()


def run(args, env=None):
    e = dict(os.environ)
    e.update(env or {})
    p = subprocess.run(["python3", TOOL] + args, capture_output=True, text=True, env=e, timeout=600)
    return p.returncode, p.stdout + p.stderr


class StreamUpdate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="steampending-")
        self.r = Root(self.tmp)
        self.web1 = make_zip([("steamrtarm64/", None), ("steamrtarm64/libcef.so", b"cef-1" * 4000),
                              ("steamrtarm64/old_only.so", b"gone in 2"), ("steamrtarm64/libcef.so.1", b"libcef.so", "link")])
        self.web2 = make_zip([("steamrtarm64/", None), ("steamrtarm64/libcef.so", b"cef-2" * 5000),
                              ("steamrtarm64/libcef.so.1", b"libcef.so", "link"), ("steamrtarm64/new.so", b"new in 2")])
        self.ui = make_zip([("steamui\\css/", None), ("steamui\\css\\a.css", b"body{}"), ("steam.sh", b"#!/bin/sh\n")])
        self.other = make_zip([("linux64/x86only.so", b"x86")])
        self.v1 = self.r.manifest("100", [("steamui_websrc_all", self.ui, True), ("webkit_linuxarm64_linuxarm64", self.web1, True)])
        self.installed1 = steam_installed([self.ui, self.web1])
        self.r.unpack([self.ui, self.web1])
        open(os.path.join(self.r.pkg, NAME + ".manifest"), "w").write(self.v1)
        open(os.path.join(self.r.pkg, NAME + ".installed"), "wb").write(self.installed1)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def pending(self, blocks):
        v2 = self.r.manifest("200", blocks)
        open(os.path.join(self.r.pkg, NAME), "w").write(v2)
        return v2

    def test_pending_update_installed_with_steams_bookkeeping(self):
        v2 = self.pending([("steamui_websrc_all", self.ui, True), ("webkit_linuxarm64_linuxarm64", self.web2, True)])
        rc, out = run([self.r.root])
        self.assertEqual(rc, 0, out)
        self.assertIn("client update 200 installed by DroidDeck: 1 of 2 packages unpacked", out)
        self.assertEqual(self.r.read("steamrtarm64/libcef.so"), b"cef-2" * 5000)
        self.assertEqual(self.r.read("steamrtarm64/new.so"), b"new in 2")
        self.assertFalse(os.path.exists(os.path.join(self.r.root, "steamrtarm64/old_only.so")))
        self.assertEqual(os.readlink(os.path.join(self.r.root, "steamrtarm64/libcef.so.1")), "libcef.so")
        want = steam_installed([self.ui, self.web2])
        self.assertEqual(self.r.read("package/%s.installed" % NAME), want)
        self.assertEqual(self.r.read("package/%s.manifest" % NAME).decode(), v2)
        self.assertFalse(os.path.exists(os.path.join(self.r.pkg, "droiddeck-stream-tmp")))
        old_vz = [n for n in os.listdir(self.r.pkg) if n.startswith("webkit") and n.endswith("_%d" % len(make_vz(self.web1)))]
        self.assertEqual(old_vz, [], "the replaced package is dropped like Steam's clean-up does")
        rc, out = run([self.r.root])
        self.assertEqual((rc, out.strip()), (0, ""), "second start: nothing pending, nothing said")

    def test_nothing_pending_changes_nothing(self):
        open(os.path.join(self.r.pkg, NAME), "w").write(self.v1)
        before = self.r.read("package/%s.installed" % NAME)
        rc, out = run([self.r.root])
        self.assertEqual((rc, out.strip()), (0, ""))
        self.assertEqual(self.r.read("package/%s.installed" % NAME), before)

    def test_left_to_steam_when_a_package_is_missing_or_wrong(self):
        self.pending([("steamui_websrc_all", self.ui, True), ("webkit_linuxarm64_linuxarm64", self.web2, True)])
        vz = [n for n in os.listdir(self.r.pkg) if n.startswith("webkit") and ".vz." in n and n.endswith("_%d" % len(make_vz(self.web2)))][0]
        with open(os.path.join(self.r.pkg, vz), "r+b") as f:
            f.seek(20)
            f.write(b"\0\0\0\0")
        rc, out = run([self.r.root])
        self.assertEqual(rc, 3, out)
        self.assertIn("left to Steam", out)
        self.assertIn("does not match its checksum", out)
        self.assertEqual(self.r.read("steamrtarm64/libcef.so"), b"cef-1" * 4000, "nothing unpacked")
        self.assertEqual(self.r.read("package/%s.installed" % NAME), self.installed1)
        os.unlink(os.path.join(self.r.pkg, vz))
        rc, out = run([self.r.root])
        self.assertEqual(rc, 3, out)
        self.assertIn("is not downloaded", out)

    def test_left_to_steam_when_steams_list_is_not_ours(self):
        """Self-check: Steam's .installed on this phone must come out byte-for-byte, else nothing is touched."""
        odd = self.installed1.replace(b"VERSION=3", b"VERSION=4")
        open(os.path.join(self.r.pkg, NAME + ".installed"), "wb").write(odd)
        self.pending([("steamui_websrc_all", self.ui, True), ("webkit_linuxarm64_linuxarm64", self.web2, True)])
        rc, out = run([self.r.root])
        self.assertEqual(rc, 3, out)
        self.assertIn("is not the one Steam wrote", out)
        self.assertEqual(self.r.read("steamrtarm64/libcef.so"), b"cef-1" * 4000)

    def test_arm64_installer_package_set(self):
        """Steam's list on an arm64 phone may cover only _all + _linuxarm64_linuxarm64 (the set our installer takes)."""
        v1 = self.r.manifest("100", [("steamui_websrc_all", self.ui, True), ("bins_linuxarm64", self.other, False),
                                     ("webkit_linuxarm64_linuxarm64", self.web1, True)])
        open(os.path.join(self.r.pkg, NAME + ".manifest"), "w").write(v1)
        self.pending([("steamui_websrc_all", self.ui, True), ("bins_linuxarm64", self.other, False),
                      ("webkit_linuxarm64_linuxarm64", self.web2, True)])
        for n in os.listdir(self.r.pkg):
            if n.startswith("bins_linuxarm64.zip."):
                os.unlink(os.path.join(self.r.pkg, n))  # Steam on arm64 never fetched it
        rc, out = run([self.r.root])
        self.assertEqual(rc, 0, out)
        self.assertEqual(self.r.read("package/%s.installed" % NAME), steam_installed([self.ui, self.web2]))
        self.assertFalse(os.path.exists(os.path.join(self.r.root, "linux64/x86only.so")))

    def test_session_runs_it_only_on_low_ram_phones(self):
        text = open(SESSION).read()
        i = text.index('step "starting the Steam client${DD_STEAM_UI:+ ($DD_STEAM_UI UI)}"')
        hook = text[text.rindex("dd_steam_stream_update", 0, i) - 200:i]
        self.assertIn('droiddeck-steam-pending "$steam_root"', text)
        files = open(os.path.join(HERE, "..", "..", "app", "src", "main", "java", "com", "droiddeck", "launcher", "session",
                                  "SessionFiles.kt")).read()
        self.assertIn('"usr/local/bin/droiddeck-steam-pending" to "usr/local/bin/droiddeck-steam-pending"', files,
                      "the script reaches the guest")
        body = text[text.index("dd_steam_stream_update() {"):]
        body = body[:body.index("\n}\n") + 3]
        for kb, forced, called in ((3741000, "", True), (4718592, "", True), (4718593, "", False), (11800000, "", False),
                                   (11800000, "1", True), (3741000, "0", False)):
            with tempfile.TemporaryDirectory() as d:
                mi = os.path.join(d, "meminfo")
                open(mi, "w").write("MemTotal:       %d kB\n" % kb)
                log = os.path.join(d, "called")
                script = ("droiddeck-steam-pending() { echo \"$@\" > %s; }\n%s\nDD_MEMINFO=%s DD_STEAM_STREAM_UPDATE=%s "
                          "steam_root=/r dd_steam_stream_update\n" % (log, body, mi, forced))
                subprocess.run(["bash", "-c", script], check=True, timeout=30)
                self.assertEqual(os.path.exists(log), called, (kb, forced))
        self.assertIn("dd_steam_stream_update", hook)


@unittest.skipUnless(os.environ.get("STEAM_REAL_ROOT"), "STEAM_REAL_ROOT not set (the PC's Steam folder)")
class RealSteamFiles(unittest.TestCase):
    def test_real_installed(self):
        """Steam's own .installed, made again byte-for-byte from its installed manifest's packages (read only)."""
        rc, out = run(["--verify", os.environ["STEAM_REAL_ROOT"]])
        self.assertEqual(rc, 0, out)
        self.assertIn("made again exactly", out)


if __name__ == "__main__":
    unittest.main()
