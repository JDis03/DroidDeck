#!/usr/bin/env python3
"""MaliBridge has no Venus route: fail when an APK carries any Venus part.

Usage: check_apk_no_venus.py APK [APK ...]. Prints every hit and the file count it read; exits 1 on any hit, 2 on a bad APK.
Checked: file paths (Venus ICD, virglrenderer's vtest server, the Venus-only GL probe, the Venus-route Mali compat layer),
the session preload (the Venus kopper hook reads VN_DEBUG), and the app code (VenusComponent, the vtest server name).
"""
import re
import sys
import zipfile

PATHS = re.compile(r'venus|virgl|virtio|glprobe|mali_compat|droiddeck-mali/', re.IGNORECASE)
CONTENT = {
    'assets/linuxfs/libddsession.so': [b'VN_DEBUG'],
}
DEX = [b'VenusComponent', b'libvirgl_test_server', b'libvulkan_virtio']


def hits(apk):
    found = []
    with zipfile.ZipFile(apk) as z:
        names = z.namelist()
        for n in names:
            if PATHS.search(n):
                found.append(f'file {n}')
        for n, needles in CONTENT.items():
            if n in names:
                data = z.read(n)
                found += [f'{n} has {s.decode()}' for s in needles if s in data]
        for n in names:
            if re.fullmatch(r'classes\d*\.dex', n):
                data = z.read(n)
                found += [f'{n} has {s.decode()}' for s in DEX if s in data]
    return len(names), found


def main(argv):
    if len(argv) < 2:
        print(__doc__.strip().splitlines()[2], file=sys.stderr)
        return 2
    rc = 0
    for apk in argv[1:]:
        try:
            count, found = hits(apk)
        except (OSError, zipfile.BadZipFile) as e:
            print(f'NOVENUS {apk}: cannot read ({e})')
            return 2
        for h in found:
            print(f'NOVENUS HIT {apk}: {h}')
        print(f'NOVENUS {"FAIL" if found else "PASS"} {apk}: {count} files read, {len(found)} hit(s)')
        if found:
            rc = 1
    return rc


if __name__ == '__main__':
    sys.exit(main(sys.argv))
