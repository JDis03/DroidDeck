import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
SRC = REPO / 'app/src/main/cpp/waylandcomp/src'


def vulkan_headers():
    candidates = [Path('/usr/include/vulkan'), Path('/opt/homebrew/include/vulkan')]
    for name in ('ANDROID_NDK_HOME', 'ANDROID_NDK_ROOT', 'NDK_HOME'):
        if os.environ.get(name):
            candidates.extend(Path(os.environ[name]).glob('toolchains/llvm/prebuilt/*/sysroot/usr/include/vulkan'))
    for sdk in {Path(os.environ.get('ANDROID_HOME', '/nonexistent')),
                Path(os.environ.get('ANDROID_SDK_ROOT', '/nonexistent')),
                Path.home() / 'Library/Android/sdk', Path.home() / 'Android/Sdk'}:
        candidates.extend(sdk.glob('ndk/*/toolchains/llvm/prebuilt/*/sysroot/usr/include/vulkan'))
    return next((p for p in candidates if (p / 'vulkan.h').is_file()), None)


class CompPrioTest(unittest.TestCase):
    """The compositor queue's priority learned per device (comp_prio.c): HIGH where this GPU and driver were seen
    stalling (or a G925-class GPU with nothing known), NORMAL elsewhere and where HIGH did not help."""

    @classmethod
    def setUpClass(cls):
        compiler = shutil.which(os.environ.get('CC', 'cc'))
        if compiler is None:
            raise unittest.SkipTest('A host C compiler is required for the comp_prio test')
        headers = vulkan_headers()
        if headers is None:
            raise unittest.SkipTest('Vulkan headers from the Android NDK or system SDK are required')
        cls.temp = tempfile.TemporaryDirectory(prefix='droiddeck-comp-prio-')
        cls.addClassCleanup(cls.temp.cleanup)
        folder = Path(cls.temp.name)
        shutil.copytree(headers, folder / 'include/vulkan', ignore=shutil.ignore_patterns('*.hpp'))
        if (headers.parent / 'vk_video').is_dir():
            shutil.copytree(headers.parent / 'vk_video', folder / 'include/vk_video')
        cls.binary = folder / 'comp-prio'
        build = subprocess.run([compiler, '-std=c11', '-D_DEFAULT_SOURCE', '-O1', '-Wall', '-Wextra', '-Werror',
                                '-I' + str(folder / 'include'), '-I' + str(SRC),
                                str(REPO / 'tools/tests/comp_prio_harness.c'), str(SRC / 'comp_prio.c'),
                                '-o', str(cls.binary)], capture_output=True, text=True)
        if build.returncode:
            raise RuntimeError(build.stderr)

    def check(self, case):
        with tempfile.TemporaryDirectory(prefix='droiddeck-comp-prio-case-') as work:
            result = subprocess.run([str(self.binary), case, work], capture_output=True, text=True, timeout=30)
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertEqual('PASS', result.stdout.strip())

    def test_the_priority_extension_is_picked_only_when_high_is_wanted(self):
        self.check('priority')

    def test_the_compositor_priority_follows_the_device_record(self):
        # HIGH where this GPU+driver was seen stalling (or a G925 with nothing known); NORMAL elsewhere and where HIGH did not help.
        self.check('comp_decision')

    def test_the_priority_record_round_trips_and_damaged_or_other_driver_records_start_over(self):
        self.check('comp_record')

    def test_a_session_is_stalled_after_three_windows_of_long_fence_waits(self):
        self.check('comp_verdict')

    def test_two_sessions_in_one_process_keep_the_first_ones_stall_on_disk(self):
        self.check('comp_sessions')

    def test_long_fence_waits_without_lost_frames_are_not_a_stall(self):
        # G720 11-11: waits over 25 ms with 1-3% lost stays NORMAL; G925 with 7-61% lost still flips; 3% is the line.
        self.check('comp_felt_loss')

    def test_a_record_from_the_long_waits_only_rule_is_not_used(self):
        self.check('comp_old_record')


class CompPrioWiringTest(unittest.TestCase):
    """The compositor's device creation around comp_prio.c."""

    def test_the_priority_struct_is_chained_only_when_an_extension_was_picked(self):
        present = (SRC / 'vk_present.c').read_text()
        self.assertIn('cpr_priority_ext(', present)
        # One place chains the struct, guarded by the pick; the plain device path stays as it was.
        self.assertEqual(1, len(re.findall(r'qci\.pNext\s*=\s*&', present)))
        self.assertRegex(present, r'if \(prio_ext\)[^;]*qci\.pNext\s*=\s*&')


if __name__ == '__main__':
    unittest.main()
