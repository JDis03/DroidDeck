import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[2]
NS = ROOT / 'app/src/main/cpp/adrenotools/lib/linkernsbypass'

STUBS = {
    'android/dlext.h': '''#pragma once
#include <stdint.h>
#include <stddef.h>
struct android_namespace_t;
enum { ANDROID_DLEXT_USE_LIBRARY_FD = 0x10, ANDROID_DLEXT_USE_NAMESPACE = 0x200 };
typedef struct { uint64_t flags; void *reserved_addr; size_t reserved_size; int relro_fd; int library_fd;
  int64_t library_fd_offset; struct android_namespace_t *library_namespace; } android_dlextinfo;
extern "C" void *android_dlopen_ext(const char *, int, const android_dlextinfo *);
''',
    'android/log.h': '''#pragma once
enum { ANDROID_LOG_INFO = 4, ANDROID_LOG_WARN = 5, ANDROID_LOG_ERROR = 6 };
#include <stdio.h>
#define __android_log_print(prio, tag, ...) (fprintf(stderr, __VA_ARGS__), 0)
''',
    'android/api-level.h': '''#pragma once
extern "C" int android_get_device_api_level();
''',
}


class LinkerNsLazyTest(unittest.TestCase):
    """linkernsbypass touches the linker (mprotect + calls into libdl's code) only when a custom driver
    asks for it, never from a load-time constructor of every library that links it."""

    @unittest.skipUnless(sys.platform.startswith('linux') and shutil.which('c++'), 'requires a Linux C++ compiler')
    def test_lazy_resolve(self):
        with tempfile.TemporaryDirectory() as tmp:
            stubs = pathlib.Path(tmp) / 'stubs'
            for name, text in STUBS.items():
                p = stubs / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)
            binary = pathlib.Path(tmp) / 'linkerns-lazy'
            subprocess.run([
                'c++', '-std=c++17', '-Wall', '-include', 'limits.h', '-include', 'sys/syscall.h', '-I', str(stubs), '-I', str(NS),
                str(ROOT / 'tools/tests/linkerns_lazy_harness.cpp'), str(NS / 'android_linker_ns.cpp'),
                str(NS / 'elf_soname_patcher.cpp'), '-ldl', '-o', str(binary),
            ], check=True)
            out = subprocess.run([str(binary)], timeout=10, capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
            self.assertIn('OK: linkerns_lazy', out.stdout)


if __name__ == '__main__':
    unittest.main()
