import os
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[2]
ADRENO = ROOT / 'app/src/main/cpp/adrenotools'
NS = ADRENO / 'lib/linkernsbypass'
HOOK = ADRENO / 'src/hook'
TESTS = ROOT / 'tools/tests'

STUBS = {
    'android/dlext.h': '''#pragma once
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
struct android_namespace_t;
typedef struct android_namespace_t android_namespace_t;
enum { ANDROID_DLEXT_USE_LIBRARY_FD = 0x10, ANDROID_DLEXT_USE_NAMESPACE = 0x200 };
typedef struct { uint64_t flags; void *reserved_addr; size_t reserved_size; int relro_fd; int library_fd;
  int64_t library_fd_offset; struct android_namespace_t *library_namespace; } android_dlextinfo;
void *android_dlopen_ext(const char *, int, const android_dlextinfo *);
#ifdef __cplusplus
}
#endif
''',
    'android/log.h': '''#pragma once
enum { ANDROID_LOG_INFO = 4, ANDROID_LOG_WARN = 5, ANDROID_LOG_ERROR = 6 };
#include <stdio.h>
#define __android_log_print(prio, tag, ...) (fprintf(stderr, "%s: ", tag), fprintf(stderr, __VA_ARGS__), fputc('\\n', stderr), 0)
''',
    'android/api-level.h': '''#pragma once
extern "C" int android_get_device_api_level();
''',
}


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise AssertionError(' '.join(map(str, cmd)) + '\n' + r.stdout + r.stderr)


class LinkerNsTwoLibTest(unittest.TestCase):
    """S24 test88: every library linking the static linkernsbypass has its own copy; libhook_impl.so's first
    call (android_get_exported_namespace in hook_android_load_sphal_library) must resolve or fail closed."""

    @classmethod
    def setUpClass(cls):
        if not (sys.platform.startswith('linux') and platform.machine() == 'x86_64' and shutil.which('c++') and shutil.which('ar')):
            raise unittest.SkipTest('requires an x86_64 Linux C++ compiler')
        cls.tmp = tempfile.TemporaryDirectory()
        t = pathlib.Path(cls.tmp.name)
        stubs = t / 'stubs'
        for name, text in STUBS.items():
            p = stubs / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text)
        cxx = ['c++', '-std=c++17', '-Wall', '-fPIC', '-include', 'limits.h', '-include', 'sys/syscall.h',
               '-I', str(stubs), '-I', str(NS), '-I', str(ADRENO / 'include'), '-I', str(HOOK)]
        objs = []
        for src in ('android_linker_ns.cpp', 'elf_soname_patcher.cpp'):
            o = t / (src + '.o')
            run(cxx + ['-c', str(NS / src), '-o', str(o)])
            objs.append(str(o))
        lib = t / 'liblinkernsbypass.a'
        run(['ar', 'rcs', str(lib)] + objs)
        cls.driver = t / 'libtwolib_driver.so'
        run(cxx + ['-shared', str(TESTS / 'linkerns_twolib_driver.cpp'), str(lib),
                   '-Wl,--exclude-libs,liblinkernsbypass.a', '-o', str(cls.driver)])
        cls.hook = t / 'libtwolib_hook.so'  # like hook/CMakeLists.txt: hook_impl + linkernsbypass, no exclude
        run(cxx + ['-shared', '-fvisibility=hidden', '-D__user=', str(HOOK / 'hook_impl.cpp'), str(lib), '-o', str(cls.hook)])
        cls.exe = t / 'linkerns-twolib'
        run(cxx + ['-rdynamic', str(TESTS / 'linkerns_twolib_harness.cpp'), '-ldl', '-o', str(cls.exe)])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def harness(self, api):
        env = dict(os.environ, TWOLIB_API=str(api))
        out = subprocess.run([str(self.exe), str(self.driver), str(self.hook)], timeout=10, capture_output=True, text=True, env=env)
        text = out.stdout + out.stderr
        print(text)
        self.assertEqual(out.returncode, 0, 'rc %d (negative = signal; -11 = the SIGSEGV pc 0 of the S24)\n%s' % (out.returncode, text))
        self.assertIn('OK: linkerns_twolib', out.stdout)
        return text

    def test_hook_copy_resolves_on_first_use(self):
        text = self.harness(30)
        self.assertIn('hook_android_dlopen_ext: filename: vulkan.samsung.so', text)
        self.assertIn('hook_android_dlopen_ext: loading custom driver: /drv/vulkan.radeon.so', text)

    def test_hook_copy_fails_closed(self):
        text = self.harness(27)
        self.assertIn('linkernsbypass: android_get_exported_namespace unresolved', text)
        self.assertNotIn('hook_android_dlopen_ext: filename', text)


if __name__ == '__main__':
    unittest.main()
