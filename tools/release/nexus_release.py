#!/usr/bin/env python3
"""Nexus's release version, and the last check of the APK given to other people (tools/nexus.sh publicar).

  nexus_release.py tag                                   prints this tree's release tag (tools/release/nexus-release.txt)
  nexus_release.py launcher <exe> [--reviewed]           looks for keys and personal data in the ForeverPlus launcher
  nexus_release.py check <apk> --commit <sha> [...]      refuses an APK that must not be published

launcher prints what it finds and fails on it: anyone can take the exe out of a published APK. --reviewed accepts personal
data the owner has looked at, never a key.
check needs --launcher, the exe the APK must carry, and --build-tools (or BUILD_TOOLS), the folder of the Android SDK with
aapt and apksigner. The packs and catalogs the app downloads have their own checks: check_pack_pins.py --published and
check_catalog_pins.py --online.
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[2]
PACKAGE = 'io.github.jdis03.nexus'
LABEL = 'Nexus'
REPO = 'JDis03/DroidDeck'
LAUNCHER = 'assets/foreverplus/ForeverPlus-Mali.exe'
NOTICES = ['assets/licenses/nexus/' + name for name in ('LICENSE', 'NOTICE.malibridge', 'NOTICE.foreverplus')]
KEYS = {
    'a private key': r'-----BEGIN [A-Z ]*PRIVATE KEY-----',
    'a GitHub token': r'gh[pousr]_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{30,}',
    'an API key': r'AKIA[0-9A-Z]{16}|AIza[0-9A-Za-z_-]{35}|\bsk-[A-Za-z0-9_-]{20,}|xox[abprs]-[A-Za-z0-9-]{10,}',
    'a Discord webhook': r'discord(?:app)?\.com/api/webhooks/[0-9]+/\S+',
    'a signed-in session (JWT)': r'eyJ[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{5,}',
}
PERSONAL = {
    'a personal folder': r'(?:/home/|/Users/|[A-Za-z]:\\Users\\)[^/\\\s"]+',
    'an e-mail address': r'[A-Za-z0-9](?:[A-Za-z0-9._%+-]*[A-Za-z0-9])?@[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)*\.[A-Za-z]{2,}',
    'an address of a private network': r'(?<![0-9.])(?:10\.[0-9]{1,3}|192\.168|172\.(?:1[6-9]|2[0-9]|3[01]))(?:\.[0-9]{1,3}){2}(?![0-9.])',
}


def tag(root=ROOT):
    lines = [line.strip() for line in (root / 'tools/release/nexus-release.txt').read_text().splitlines()]
    value = next((line for line in lines if line and not line.startswith('#')), '')
    if not re.fullmatch(r'v[0-9]+\.[0-9]+(\.[0-9]+){0,2}', value):
        raise ValueError(f"tools/release/nexus-release.txt must hold a version like v0.1.0, not '{value}'")
    return value


def version_code(value):
    """The versionCode app/nexus-release.gradle gives this tag."""
    numbers = [int(n) for n in value[1:].split('.')]
    major, minor, patch, hotfix = numbers + [0] * (4 - len(numbers))
    return ((major * 100 + minor) * 100 + patch) * 10 + hotfix


def run(*command):
    done = subprocess.run([str(part) for part in command], text=True, capture_output=True)
    if done.returncode:
        raise ValueError(f'{Path(command[0]).name} failed: {(done.stderr or done.stdout).strip()[:400]}')
    return done.stdout


def badging_problems(badging, value):
    found = re.search(r"^package: name='([^']*)' versionCode='([^']*)' versionName='([^']*)'", badging, re.M)
    if not found:
        return ['aapt reads no package in the APK']
    problems = [f'{what} is {have!r}, not {want!r}' for what, have, want in [
        ('the package', found[1], PACKAGE),
        ('versionCode', found[2], str(version_code(value))),
        ('versionName', found[3], value[1:]),
    ] if have != want]
    label = re.search(r"^application-label:'([^']*)'", badging, re.M)
    if not label or label[1] != LABEL:
        problems.append(f'the app is called {label[1] if label else None!r}, not {LABEL!r}')
    if re.search(r'^application-debuggable', badging, re.M):
        problems.append('the APK is debuggable: any program on the PC it is plugged into could read the account data')
    return problems


def launcher_findings(data, patterns):
    """What the exe's texts hold, plain or UTF-16 as Windows programs store them."""
    texts = [t.decode('ascii') for t in re.findall(rb'[\x20-\x7e]{5,}', data)]
    texts += [t.decode('utf-16-le') for t in re.findall(rb'(?:[\x20-\x7e]\x00){5,}', data)]
    return sorted({f'{what}: {found[0]}' for text in texts for what, pattern in patterns.items() for found in re.finditer(pattern, text)})


def content_problems(apk, commit, launcher):
    """launcher: the SHA-256 of the exe the APK must carry."""
    problems = []
    with ZipFile(apk) as package:
        names = package.namelist()
        dex = b''.join(package.read(n) for n in names if re.fullmatch(r'classes[0-9]*\.dex', n))
        carried = hashlib.sha256(package.read(LAUNCHER)).hexdigest() if LAUNCHER in names else None
    if carried is None:
        problems.append('the APK lacks the ForeverPlus launcher: whoever updates would lose WoW Forever+')
    elif carried != launcher:
        problems.append(f'the APK carries another ForeverPlus launcher ({carried[:12]}) than the one checked ({launcher[:12]})')
    problems += [f'the APK lacks {name}' for name in NOTICES if name not in names]
    # The strings of BuildConfig, as dex files store them: length, text, zero.
    if REPO.encode() + b'\0' not in dex:
        problems.append(f'in-app updates are off, or follow another repository than {REPO}')
    if commit.encode() + b'\0' not in dex:
        problems.append(f'the APK was not built from {commit}')
    return problems


def signer_problems(certificates, expected):
    found = sorted(set(re.findall(r'^.*Signer.* certificate SHA-256 digest: ([0-9a-f]{64})$', certificates, re.M)))
    return [] if found == [expected] else [f'the APK is signed by {found}, not by the key in keystore/nexus-signer.sha256']


def check(apk, commit, launcher, build_tools, signer, root=ROOT):
    build_tools = Path(build_tools)
    expected = Path(signer).read_text().strip()
    return (badging_problems(run(build_tools / 'aapt', 'dump', 'badging', apk), tag(root))
            + content_problems(apk, commit, hashlib.sha256(Path(launcher).read_bytes()).hexdigest())
            + signer_problems(run(build_tools / 'apksigner', 'verify', '--min-sdk-version', '28', '--print-certs', apk), expected))


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    orders = parser.add_subparsers(dest='order', required=True)
    orders.add_parser('tag')
    launching = orders.add_parser('launcher')
    launching.add_argument('exe')
    launching.add_argument('--reviewed', action='store_true')
    checking = orders.add_parser('check')
    checking.add_argument('apk')
    checking.add_argument('--commit', required=True)
    checking.add_argument('--launcher', required=True)
    checking.add_argument('--build-tools', default=os.environ.get('BUILD_TOOLS'))
    checking.add_argument('--signer', default=ROOT / 'keystore/nexus-signer.sha256')
    options = parser.parse_args(argv)
    if options.order == 'tag':
        print(tag())
        return 0
    if options.order == 'launcher':
        data = Path(options.exe).read_bytes()
        keys, personal = launcher_findings(data, KEYS), launcher_findings(data, PERSONAL)
        for finding in keys + personal:
            print('launcher: ' + finding)
        return 1 if keys or (personal and not options.reviewed) else 0
    if not options.build_tools:
        parser.error('--build-tools or BUILD_TOOLS is needed')
    problems = check(options.apk, options.commit, options.launcher, options.build_tools, options.signer)
    for problem in problems:
        print('nexus release: ' + problem, file=sys.stderr)
    return 1 if problems else 0


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv[1:]))
    except (OSError, ValueError) as error:
        sys.exit(f'nexus release: {error}')
