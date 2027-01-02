import contextlib
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from zipfile import ZipFile

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS / 'release'))
import nexus_release

COMMIT = 'c' * 40
SIGNER = 'a' * 64
BADGING = ("package: name='io.github.jdis03.nexus' versionCode='1000' versionName='0.1.0' platformBuildVersionName='15'\n"
           "sdkVersion:'26'\napplication-label:'Nexus'\n")
EXE = b'MZ launcher'
CERTIFICATES = f'Signer (minSdkVersion=28, maxSdkVersion=2147483647) certificate SHA-256 digest: {SIGNER}\n'


def write_apk(path, commit=COMMIT, updates=True, extra=(), without=(), launcher=EXE):
    dex = b'\x28' + commit.encode() + b'\0' + (b'\x10JDis03/DroidDeck\0' if updates else b'')
    with ZipFile(path, 'w') as package:
        package.writestr('classes.dex', b'dex')
        package.writestr('classes2.dex', dex)
        for name in [nexus_release.LAUNCHER, *nexus_release.NOTICES, *extra]:
            if name not in without:
                package.writestr(name, launcher if name == nexus_release.LAUNCHER else 'x')
    return path


class VersionTest(unittest.TestCase):
    def test_the_tree_holds_a_valid_version_above_the_first_builds(self):
        self.assertGreater(nexus_release.version_code(nexus_release.tag()), 20)

    def test_the_version_code_rises_with_every_kind_of_release(self):
        tags = ['v0.1', 'v0.1.0.1', 'v0.1.1', 'v0.2.0', 'v0.10.0', 'v1.0.0', 'v1.0.0.9', 'v1.0.1']
        codes = [nexus_release.version_code(tag) for tag in tags]
        self.assertEqual(sorted(set(codes)), codes)
        self.assertEqual(1000, codes[0])

    def test_anything_but_a_version_is_refused(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root) / 'tools/release').mkdir(parents=True)
            for text in ['', '# v1.0.0\n', '1.0.0\n', 'v1\n', 'v1.0.0-beta\n']:
                (Path(root) / 'tools/release/nexus-release.txt').write_text(text)
                with self.assertRaises(ValueError, msg=text):
                    nexus_release.tag(Path(root))


class CheckTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.apk = Path(temporary.name) / 'app.apk'

    def contents(self, **changes):
        return ' '.join(nexus_release.content_problems(write_apk(self.apk, **changes), COMMIT, hashlib.sha256(EXE).hexdigest()))

    def test_a_right_apk_passes(self):
        self.assertEqual('', self.contents())
        self.assertEqual([], nexus_release.badging_problems(BADGING, 'v0.1.0'))
        self.assertEqual([], nexus_release.signer_problems(CERTIFICATES, SIGNER))

    def test_an_apk_without_the_launcher_or_with_another_one_is_refused(self):
        self.assertIn('lacks the ForeverPlus launcher', self.contents(without=[nexus_release.LAUNCHER]))
        self.assertIn('another ForeverPlus launcher', self.contents(launcher=b'MZ older'))

    def test_an_apk_without_updates_notices_or_the_right_commit_is_refused(self):
        self.assertIn('updates are off', self.contents(updates=False))
        self.assertIn('not built from', self.contents(commit='d' * 40))
        self.assertIn('NOTICE.malibridge', self.contents(without=[nexus_release.NOTICES[1]]))

    def test_another_package_version_label_or_a_debug_build_is_refused(self):
        for change in [('jdis03.nexus', 'jdis03.other'), ("'1000'", "'20'"), ("'0.1.0'", "'0.7.11'"), ("'Nexus'", "'DroidDeck'"),
                       ("sdkVersion:'26'", 'application-debuggable')]:
            self.assertEqual(1, len(nexus_release.badging_problems(BADGING.replace(*change), 'v0.1.0')), change)
        self.assertTrue(nexus_release.badging_problems('', 'v0.1.0'))

    def test_another_signer_or_a_second_one_is_refused(self):
        other = CERTIFICATES.replace(SIGNER, 'b' * 64)
        for certificates in ['', other, CERTIFICATES + other]:
            self.assertTrue(nexus_release.signer_problems(certificates, SIGNER))


class LauncherTest(unittest.TestCase):
    def found(self, *texts, patterns=None):
        data = b'\x00\x01'.join([b'MZ', *texts])
        return nexus_release.launcher_findings(data, patterns or {**nexus_release.KEYS, **nexus_release.PERSONAL})

    def test_what_the_launcher_needs_is_no_finding(self):
        self.assertEqual([], self.found(
            b'https://play.wowforeverplus.net/discord/server-updates.json', 'tu cuenta @forever.plus'.encode('utf-16-le'),
            b'https://github.com/apazosg/ClassicForever-android', b'1.60.1.70755', b'/root/Storage/wow/World of Warcraft',
            b'http://us.patch.battle.net:1119/wowf/versions', b', non-@forever.plus saved login removed', bytes(range(256)) * 40))

    def test_keys_and_personal_data_are_found_in_both_kinds_of_text(self):
        for text, patterns in [
            ('-----BEGIN RSA ' + 'PRIVATE KEY-----', nexus_release.KEYS), ('token=ghp_' + 'a1B2' * 9, nexus_release.KEYS),
            ('https://discord.com/api/webhooks/123/abc', nexus_release.KEYS), ('/home/someone/src/main.c', nexus_release.PERSONAL),
            ('C:\\Users\\someone\\x.pdb', nexus_release.PERSONAL), ('write to me@example.org', nexus_release.PERSONAL),
            ('http://192.168.1.20:8080', nexus_release.PERSONAL),
        ]:
            for data in [text.encode(), text.encode('utf-16-le')]:
                self.assertEqual(1, len(self.found(data, patterns=patterns)), text)

    def test_a_review_accepts_personal_data_but_never_a_key(self):
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / 'x.exe'
            for text, plain, reviewed in [(b'fine here', 0, 0), (b'/home/someone/x', 1, 0), (b'ghp_' + b'a1B2' * 9, 1, 1)]:
                exe.write_bytes(b'MZ\0' + text)
                with open(os.devnull, 'w') as quiet, contextlib.redirect_stdout(quiet):
                    self.assertEqual((plain, reviewed), (nexus_release.main(['launcher', str(exe)]),
                                                         nexus_release.main(['launcher', str(exe), '--reviewed'])), text)


def script(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    path.chmod(0o755)


class PublicarTest(unittest.TestCase):
    """tools/nexus.sh publicar with a stand-in build and signature: what it refuses, and that it uploads nothing."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.repo, self.home, self.origin = root / 'repo', root / 'home', root / 'origin.git'
        for name in ['nexus.sh', 'release/nexus_release.py', 'release/nexus-release.txt']:
            (self.repo / 'tools' / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(TOOLS / name, self.repo / 'tools' / name)
        self.tag = nexus_release.tag()
        script(self.repo / 'tools/build_local.sh', f'''#!/bin/sh
set -e
env | grep -E '^(DROIDDECK|NEXUS)_' | sort > "$HOME/build-env"
mkdir -p app/build/outputs/apk/release
PYTHONPATH={TOOLS / 'tests'} python3 -c '
import os, sys, test_nexus_release as t
exe = open(os.environ["NEXUS_FOREVERPLUS_EXE"], "rb").read()
t.write_apk(sys.argv[1], sys.argv[2], launcher=exe, without=sys.argv[3:])' app/build/outputs/apk/release/app-release.apk "$(git rev-parse HEAD)" $WITHOUT
''')
        script(self.repo / 'tools/release/sign-nexus.sh', '#!/bin/sh\nmkdir -p "$(dirname "$2")" && cp "$1" "$2"\n')
        for name in ['check_pack_pins', 'check_catalog_pins']:
            script(self.repo / f'tools/release/{name}.py', f'import os, sys\nsys.exit(os.environ.get("FAIL") == "{name}")\n')
        (self.repo / 'app').mkdir()
        (self.repo / 'app/build.gradle').write_text("ndkVersion = '27.3.13750724'\n")
        (self.repo / '.gitignore').write_text('/app/build/\n/private/\n__pycache__/\n')
        code = nexus_release.version_code(self.tag)
        badging = BADGING.replace("'1000'", f"'{code}'").replace("'0.1.0'", f"'{self.tag[1:]}'")
        self.sdk = self.home / 'sdk'
        for name, text in [('aapt', badging), ('apksigner', CERTIFICATES)]:
            script(self.sdk / 'build-tools/35.0.0' / name, f"#!/bin/sh\ncat <<'END'\n{text}END\n")
        # Any use of gh is a failure: publishing is the owner's own command.
        script(self.home / 'bin/gh', '#!/bin/sh\ntouch "$HOME/gh-was-called"\n')
        subprocess.run(['git', 'init', '-q', '--bare', str(self.origin)], check=True)
        self.key = self.home / 'nexus-llave/nexus-release.p12'
        script(self.key, 'not a real key')
        self.launcher = self.repo / 'private/foreverplus/ForeverPlus-Mali.exe'
        script(self.launcher, EXE.decode())
        self.git('init', '-q', '-b', 'work')
        self.git('remote', 'add', 'origin', str(self.origin))
        (self.repo / 'keystore').mkdir()
        (self.repo / 'keystore/nexus-signer.sha256').write_text(SIGNER + '\n')
        self.commit()
        self.git('push', '-q', 'origin', 'work')

    def git(self, *arguments):
        return subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@t', *arguments], cwd=self.repo, check=True,
                              capture_output=True, text=True).stdout.strip()

    def commit(self):
        self.git('add', '-A')
        self.git('commit', '-qm', 'x')

    def publicar(self, *arguments, **environment):
        base = {k: v for k, v in os.environ.items() if not k.startswith(('DROIDDECK_', 'NEXUS_'))}
        return subprocess.run([str(self.repo / 'tools/nexus.sh'), 'publicar', *arguments], capture_output=True, text=True, timeout=60,
                              env={**base, 'HOME': str(self.home), 'ANDROID_HOME': str(self.sdk), 'ADB': 'false',
                                   'PATH': f"{self.home / 'bin'}:{os.environ['PATH']}", **environment})

    @property
    def apk(self):
        return self.home / 'Nexus/publicar' / self.tag / f'Nexus-{self.tag}.apk'

    def refused(self, message, **environment):
        done = self.publicar(**environment)
        self.assertNotEqual(0, done.returncode)
        self.assertIn(message, done.stderr)
        self.assertFalse(self.apk.exists())

    def test_it_leaves_a_checked_apk_and_uploads_nothing(self):
        done = self.publicar(DROIDDECK_APP_ID_SUFFIX='.x')
        self.assertEqual(0, done.returncode, done.stderr)
        checksum = self.apk.with_name(self.apk.name + '.sha256').read_text()
        self.assertEqual(f'{hashlib.sha256(self.apk.read_bytes()).hexdigest()}  {self.apk.name}\n', checksum)
        self.assertIn(f'gh release create {self.tag} -R JDis03/DroidDeck --target {self.git("rev-parse", "HEAD")}', done.stdout)
        self.assertFalse((self.home / 'gh-was-called').exists())
        self.assertEqual('', self.git('ls-remote', '--tags', 'origin'))
        environment = (self.home / 'build-env').read_text()
        for setting in ['DROIDDECK_APP_UPDATES=1', 'DROIDDECK_NDK_VERSION=27.3.13750724']:
            self.assertIn(setting, environment)
        self.assertNotIn('SUFFIX', environment)
        self.assertNotIn('PUBLISHED_PACKS', environment)  # the APK carries its packs

    def test_a_second_run_uses_the_newer_commit(self):
        self.assertEqual(0, self.publicar().returncode)
        (self.repo / 'new').write_text('x')
        self.commit()
        self.git('push', '-q', 'origin', 'work')
        done = self.publicar()
        self.assertEqual(0, done.returncode, done.stderr)
        self.assertIn(self.git('rev-parse', 'HEAD'), done.stdout)

    def test_it_always_carries_the_launcher(self):
        self.refused('lacks the ForeverPlus launcher', WITHOUT=nexus_release.LAUNCHER)
        self.launcher.unlink()
        self.refused('Nexus se publica siempre con')

    def test_personal_data_in_the_launcher_waits_for_the_owner(self):
        self.launcher.write_bytes(EXE + b' /home/someone/x.c')
        self.refused('--launcher-revisado')
        self.assertEqual(0, self.publicar('--launcher-revisado').returncode)
        self.assertTrue(self.apk.exists())

    def test_no_key_yet(self):
        self.git('rm', '-q', 'keystore/nexus-signer.sha256')
        self.commit()
        self.refused('make-nexus-key.sh')

    def test_a_pc_without_the_key(self):
        self.key.unlink()
        self.refused('respaldo')

    def test_uncommitted_changes(self):
        (self.repo / 'app/build.gradle').write_text('changed')
        self.refused('sin commit')

    def test_a_commit_that_is_not_on_github(self):
        (self.repo / 'new').write_text('x')
        self.commit()
        self.refused('no está en GitHub')

    def test_a_version_that_already_exists(self):
        self.git('push', '-q', 'origin', f'HEAD:refs/tags/{self.tag}')
        self.refused('ya existe en GitHub')

    def test_a_download_that_is_gone(self):
        self.refused('instalación nueva', FAIL='check_catalog_pins')
        self.refused('no se puede publicar', FAIL='check_pack_pins')


FAKE_ADB = """#!/bin/sh
echo "$*" >> "$HOME/adb-calls"
case "$*" in
    devices*) printf 'List of devices attached\\nphone1\\tdevice\\n' ;;
    *get-state) echo device ;;
    *ro.serialno*) printf 'id1\\nid1\\nPhone\\n' ;;
    *install*) for apk; do :; done
        grep -q "$ACCEPTS" "$apk" && { echo Success; exit 0; }
        echo "adb: failed to install: Failure [INSTALL_FAILED_UPDATE_INCOMPATIBLE: signatures do not match]" >&2; exit 1 ;;
esac
"""


class InstallTest(unittest.TestCase):
    """A saved test build on a phone that has a published Nexus, which only takes the owner's key."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.repo, self.home = root / 'repo', root / 'home'
        (self.repo / 'tools').mkdir(parents=True)
        for name in ['nexus.sh', 'nexus_phone.py', 'adb_device.py']:
            shutil.copy(TOOLS / name, self.repo / 'tools' / name)
        script(self.repo / 'tools/release/sign-nexus.sh', '#!/bin/sh\nsed s/test-key/owner-key/ "$1" > "$2"\n')
        script(self.home / 'sdk/build-tools/35.0.0/apksigner', '#!/bin/sh\n')
        script(self.home / 'adb', FAKE_ADB)
        script(self.home / 'Nexus/apks/nexus-1.apk', 'test-key')

    def volver(self, accepts):
        return subprocess.run([str(self.repo / 'tools/nexus.sh'), 'volver', '1'], capture_output=True, text=True, timeout=60,
                              env={'PATH': os.environ['PATH'], 'HOME': str(self.home), 'ANDROID_HOME': str(self.home / 'sdk'),
                                   'ADB': str(self.home / 'adb'), 'ACCEPTS': accepts})

    def test_the_test_key_is_enough_until_a_published_nexus_is_there(self):
        script(self.home / 'nexus-llave/nexus-release.p12', 'x')
        self.assertEqual(0, self.volver('test-key').returncode)
        self.assertEqual(1, (self.home / 'adb-calls').read_text().count('install'))

    def test_a_published_nexus_gets_the_build_signed_with_the_owners_key(self):
        script(self.home / 'nexus-llave/nexus-release.p12', 'x')
        done = self.volver('owner-key')
        self.assertEqual(0, done.returncode, done.stderr)
        self.assertNotIn('uninstall', (self.home / 'adb-calls').read_text())
        self.assertEqual('test-key', (self.home / 'Nexus/apks/nexus-1.apk').read_text())

    def test_without_the_key_nothing_is_uninstalled(self):
        done = self.volver('owner-key')
        self.assertNotEqual(0, done.returncode)
        self.assertIn('No desinstales Nexus', done.stderr)


if __name__ == '__main__':
    unittest.main()
