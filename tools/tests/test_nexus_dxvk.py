import hashlib
import io
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
DLLS = ('d3d8', 'd3d9', 'd3d10core', 'd3d11', 'dxgi')
GRADLEW = '''#!/bin/sh
printf '%s\\n' "$@" > gradle-args
mkdir -p app/build/outputs/apk/debug && echo apk > app/build/outputs/apk/debug/app-debug.apk
'''


class NexusDxvkTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.repo, self.home = Path(temporary.name, 'repo'), Path(temporary.name, 'home')
        (self.repo / 'tools/linuxfs').mkdir(parents=True)
        shutil.copy(TOOLS / 'nexus.sh', self.repo / 'tools/nexus.sh')
        (self.repo / 'gradlew').write_text(GRADLEW)
        (self.repo / 'gradlew').chmod(0o755)
        fetch = self.repo / 'tools/fetch.sh'
        fetch.write_text('#!/bin/sh\necho "$1" >> "$HOME/asked"\n[ -f "$HOME/published" ] && cp "$HOME/published" "$2"\n')
        fetch.chmod(0o755)
        # the MaliBridge client, built for the same APK, is not what this tests
        bridge = self.repo / 'tools/malibridge/build-client.sh'
        bridge.parent.mkdir()
        bridge.write_text('#!/bin/sh\n')
        bridge.chmod(0o755)
        (bridge.parent / 'release.env').write_text('MALIBRIDGE_VERSION=v1\n')
        (self.home / 'Nexus').mkdir(parents=True)
        for command in (['init', '-q'], ['add', '-A'],
                        ['-c', 'user.name=t', '-c', 'user.email=t@t', 'commit', '-qm', 'x']):
            subprocess.run(['git', *command], cwd=self.repo, check=True, capture_output=True)
        self.archive = self.package('new')
        (self.repo / 'tools/linuxfs/dxvk-mali.env').write_text(
            'DXVK_MALI_VERSION=v9\nDXVK_MALI_ASSET=dxvk.tar.gz\n'
            f'DXVK_MALI_SHA256={hashlib.sha256(self.archive).hexdigest()}\n')
        self.unpacked = self.repo / 'app/build/dxvk-mali'

    def package(self, text):
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode='w:gz') as archive:
            for name in ['README.md', 'LICENSE'] + [f'arm64x/{dll}.dll' for dll in DLLS]:
                member = tarfile.TarInfo(name)
                member.size = len(text)
                archive.addfile(member, io.BytesIO(text.encode()))
        return data.getvalue()

    def build(self):
        return subprocess.run([str(self.repo / 'tools/nexus.sh'), 'compilar'], capture_output=True, text=True, timeout=60,
                              env={**os.environ, 'HOME': str(self.home), 'NEXUS_HOME': str(self.home / 'Nexus'),
                                   'NEXUS_ARM_CC': 'true',
                                   'DROIDDECK_BUILD_CACHE': str(self.home / 'cache')})

    def test_the_pinned_package_goes_to_the_build(self):
        (self.home / 'Nexus/dxvk.tar.gz').write_bytes(self.archive)
        self.unpacked.mkdir(parents=True)
        (self.unpacked / 'old.dll').write_text('old')
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual({path.name: path.read_text() for path in self.unpacked.iterdir()}, {f'{dll}.dll': 'new' for dll in DLLS})
        self.assertIn(f'-PdxvkMaliDir={self.unpacked}', (self.repo / 'gradle-args').read_text().splitlines())
        self.assertIn('v9', result.stdout)

    def test_the_build_local_cache_also_serves(self):
        (self.home / 'cache').mkdir()
        (self.home / 'cache' / f'{hashlib.sha256(self.archive).hexdigest()}-dxvk.tar.gz').write_bytes(self.archive)
        self.assertEqual(self.build().returncode, 0)

    def test_it_downloads_the_published_package_once(self):
        (self.home / 'published').write_bytes(self.archive)
        for _ in range(2):
            result = self.build()
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.home / 'asked').read_text(), 'https://github.com/JDis03/dxvk/releases/download/v9/dxvk.tar.gz\n')

    def test_another_package_or_none_stops_the_build(self):
        missing = self.build()
        self.assertIn('No pude bajar DXVK v9', missing.stderr)
        (self.home / 'Nexus/dxvk.tar.gz').write_bytes(self.package('bad'))
        wrong = self.build()
        self.assertIn('sha256 no coincide', wrong.stderr)
        for result in (missing, wrong):
            self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.repo / 'gradle-args').exists())
        self.assertFalse(self.unpacked.exists())


if __name__ == '__main__':
    unittest.main()
