"""Buffer-release bookkeeping (waylandcomp/src/buffer_release.c): second releases and releases
of a buffer shown again are named with the place that sent them; and every wl_buffer.release the compositor sends goes
through it (gamescope's "Compositor released us but we were not acquired" needs the site)."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SRC = REPO / 'app/src/main/cpp/waylandcomp/src'


class BufferReleaseDiagTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which(os.environ.get('CC', 'cc'))
        if compiler is None:
            raise unittest.SkipTest('A host C compiler is required')
        cls.temp = tempfile.TemporaryDirectory(prefix='droiddeck-brel-')
        cls.addClassCleanup(cls.temp.cleanup)
        cls.binary = Path(cls.temp.name) / 'brel-test'
        subprocess.run([compiler, '-std=c11', '-Wall', '-Werror', '-I', str(SRC), str(SRC / 'buffer_release.c'),
                        str(REPO / 'tools/tests/buffer_release_diag_harness.c'), '-o', str(cls.binary)],
                       check=True, capture_output=True, text=True)

    def check_case(self, case):
        result = subprocess.run([str(self.binary), case], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_second_release_named_with_both_sites(self):
        self.check_case('second')

    def test_release_then_main_window_attach_within_a_frame_is_counted(self):
        self.check_case('reattach')

    def test_release_while_shown_again(self):
        self.check_case('shown')

    def test_unknown_and_null_buffers_are_normal(self):
        self.check_case('unknown')

    def test_eviction_and_destroy_never_make_a_false_second(self):
        self.check_case('evict')

    def test_lines_are_capped(self):
        self.check_case('lines')

    def test_every_release_in_the_compositor_goes_through_it(self):
        text = (SRC / 'compositor.c').read_text()
        body = text[text.index('static void send_release('):]
        body = body[:body.index('\n}\n')]
        self.assertEqual(body.count('wl_buffer_send_release('), 1, 'send_release sends it once')
        self.assertEqual(text.count('wl_buffer_send_release('), 1,
                         'every other place calls send_release(surface, buffer, BREL_<site>)')
        self.assertIn('brel_attached(', text)
        self.assertIn('brel_take_summary(', text)
        cm = (REPO / 'app/src/main/cpp/waylandcomp/CMakeLists.txt').read_text()
        self.assertIn('src/buffer_release.c', cm)


if __name__ == '__main__':
    unittest.main()


class BufTraceDoubleTest(unittest.TestCase):
    """The non-Adreno buffer trace (compositor.c buf_trace_*): player logs (v0.5.6, 193 app logs, e.g. one from 2026-11-16-05-steam
    app.log: 8,298 lines, all 'DOUBLE release id 60 (site 5)') flooded app.log to its 2 MB cap within minutes. Site 5 is
    BREL_PIXEL_COPIED: a single-pixel buffer the client commits again and again is released after each copy, which is right,
    but only dma-buf attaches cleared the trace's 'released' mark, so every re-commit read as a double release. The compositor's
    own double-release gate (release_sent, 'double releases blocked') never fired in those logs."""

    def setUp(self):
        self.text = (SRC / 'compositor.c').read_text()

    def test_every_attach_clears_the_trace_mark(self):
        i = self.text.index('brel_attached(buffer, now_ns());')
        block = self.text[self.text.rindex('if (buffer) {', 0, i):self.text.index('}', i)]
        self.assertIn('buf_trace_attach(buffer);', block, 'the trace hears every attach (shm, single-pixel, cursor), not only dma-bufs')

    def test_the_double_line_is_capped_with_a_count(self):
        body = self.text[self.text.index('static void buf_trace_release(struct wl_resource *buffer, int line) {'):]  # the definition, not the declaration
        body = body[:body.index('\n}\n')]
        self.assertIn('g_buf_double_said', body, 'at most a few DOUBLE lines one by one')
        self.assertIn('more DOUBLE release', body, 'then one summary line per period with the count and the first id')
