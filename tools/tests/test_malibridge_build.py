"""The app, the bridge server and the bridge's Linux client all carry the version tools/malibridge/release.env pins."""
import tarfile
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
VERSION = re.search(r'^MALIBRIDGE_VERSION=(.+)$', (ROOT / 'tools/malibridge/release.env').read_text(), re.M).group(1)
CC = '''#!/bin/sh
printf '%s\\n' "$@" >> "$CALLS"
while [ $# -gt 0 ]; do [ "$1" = -o ] && { mkdir -p "$(dirname "$2")"; echo built > "$2"; }; shift; done
'''
GRADLEW = '''#!/bin/sh
printf '%s\\n' "$@" > gradle-args
mkdir -p app/build/outputs/apk/debug && echo apk > app/build/outputs/apk/debug/app-debug.apk
'''
DOCKER = '''#!/bin/sh
printf '%s\\n' "$@" >> "$CALLS"
[ -z "$DOCKER_DOWN" ] || exit 1
[ "$1" = run ] || exit 0
exec tools/malibridge/build-client.sh app/build/vkbridge-client "$NEXUS_TEST_CC"
'''


def script(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    path.chmod(0o755)
    return path


class MaliBridgeBuildTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.dir = Path(temporary.name)
        self.calls = self.dir / 'calls'
        self.cc = script(self.dir / 'bin/fake-gcc', CC)
        script(self.dir / 'bin/fake-strip', '#!/bin/sh\n')

    def run_script(self, *command, **extra):
        env = {**os.environ, 'HOME': str(self.dir), 'CALLS': str(self.calls), **extra}
        env.pop('NEXUS_ARM_CC', None) if 'NEXUS_ARM_CC' not in extra else None
        return subprocess.run([str(part) for part in command], env=env, capture_output=True, text=True, timeout=60)

    def test_the_app_shows_the_pinned_version(self):
        gradle = (ROOT / 'app/build.gradle').read_text()
        self.assertRegex(gradle, r"def maliBridgeVersion = rootProject\.file\('tools/malibridge/release\.env'\)")
        self.assertRegex(VERSION, r'^v\d+(\.\d+)+$')

    def test_the_server_is_built_with_the_pinned_version_and_not_this_repositorys(self):
        tools = self.dir / 'ndk/toolchains/llvm/prebuilt/host/bin'
        script(tools / 'aarch64-linux-android26-clang', CC)
        script(tools / 'llvm-strip', '#!/bin/sh\n')
        script(tools / 'llvm-readelf', '#!/bin/sh\necho "    Build ID: abc"\n')
        result = self.run_script(ROOT / 'tools/malibridge/build-server.sh', self.dir / 'ndk', self.dir / 'out',
                                 VKB_SYMBOL_STORE='none')
        self.assertEqual(result.returncode, 0, result.stderr)
        names = [line for line in self.calls.read_text().splitlines() if line.startswith('-DVKB_GIT=')]
        self.assertEqual(names, [f'-DVKB_GIT="{VERSION}"'] * 2)

    def test_the_client_carries_the_pinned_version(self):
        result = self.run_script(ROOT / 'tools/malibridge/build-client.sh', self.dir / 'client', self.cc)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.dir / 'client/usr/local/share/vkbridge/version').read_text().strip(), VERSION)

    def nexus(self, **extra):
        repo = self.dir / 'repo'
        for name in ('tools/nexus.sh', 'tools/docker_platform.sh', 'tools/docker_preflight.py', 'tools/malibridge',
                     'third_party/MaliBridge/scripts', 'third_party/MaliBridge/client', 'third_party/MaliBridge/tests/smoke.c'):
            source, target = ROOT / name, repo / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copytree(source, target) if source.is_dir() else shutil.copy(source, target)
        script(repo / 'gradlew', GRADLEW)
        # the DXVK for the same APK is not what this tests
        package = self.dir / 'Nexus/dxvk.tar.gz'
        package.parent.mkdir(exist_ok=True)
        with tarfile.open(package, 'w:gz') as archive:
            for dll in ('d3d8', 'd3d9', 'd3d10core', 'd3d11', 'dxgi'):
                archive.addfile(tarfile.TarInfo(f'arm64x/{dll}.dll'))
        (repo / 'tools/linuxfs').mkdir()
        (repo / 'tools/linuxfs/dxvk-mali.env').write_text('DXVK_MALI_VERSION=v9\nDXVK_MALI_ASSET=dxvk.tar.gz\n'
                                                          f'DXVK_MALI_SHA256={hashlib.sha256(package.read_bytes()).hexdigest()}\n')
        script(self.dir / 'bin/docker', DOCKER)
        for command in (['init', '-q'], ['add', '-A'], ['-c', 'user.name=t', '-c', 'user.email=t@t', 'commit', '-qm', 'x']):
            subprocess.run(['git', *command], cwd=repo, check=True, capture_output=True)
        # the client of an earlier build must not survive
        script(repo / 'app/build/vkbridge-client/usr/local/lib/vkbridge/old.so', 'old')
        # docker runs with the repository mounted as its working directory
        result = self.run_script('sh', '-c', f'cd {repo} && exec tools/nexus.sh compilar', NEXUS_HOME=str(self.dir / 'Nexus'),
                                 NEXUS_TEST_CC=str(self.cc), PATH=f'{self.dir / "bin"}:{os.environ["PATH"]}', **extra)
        return repo, result

    def test_nexus_builds_the_client_for_the_apk(self):
        for extra in ({}, {'NEXUS_ARM_CC': str(self.cc)}):
            with self.subTest(extra):
                self.calls.unlink(missing_ok=True)
                repo, result = self.nexus(**extra)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(f'MaliBridge {VERSION}', result.stdout)
                client = repo / 'app/build/vkbridge-client'
                self.assertIn(f'-PvkbridgeClientDir={client}', (repo / 'gradle-args').read_text().splitlines())
                self.assertEqual((client / 'usr/local/share/vkbridge/version').read_text().strip(), VERSION)
                self.assertFalse((client / 'usr/local/lib/vkbridge/old.so').exists())
                self.assertEqual('droiddeck-local-cross' in self.calls.read_text(), not extra)
                shutil.rmtree(repo)

    def test_without_the_client_nothing_is_built(self):
        repo, result = self.nexus(DOCKER_DOWN='1')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('MaliBridge', result.stderr)
        self.assertFalse((repo / 'gradle-args').exists())


if __name__ == '__main__':
    unittest.main()
