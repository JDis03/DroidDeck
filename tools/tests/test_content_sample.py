"""LOG-REVIEW 7 (added gap, the A1 family): frames reaching the compositor do not mean a visible picture (Zink drew black
while frames flowed). The compositor samples its first frames' biggest opaque picture at 16x9 inside the frame's own command
buffer and logs to wayland.log when it is one colour (black named) or has content, and a summary at the end of the window."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SRC = REPO / "app/src/main/cpp/waylandcomp/src"

MAIN = r'''
#include "content_sample.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int next_sample(void) {
    for (int i = 0; i < CS_EVERY; i++) if (cs_want()) return 1;
    return 0;
}

int main(void) {
    uint32_t px[CS_W * CS_H];
    char line[256];
    uint32_t colour; int lo, hi;
    /* cadence: frames 0, 30, 60 ... of the first CS_FRAMES */
    cs_reset();
    int want = 0;
    for (int i = 0; i < CS_FRAMES + 100; i++) want += cs_want();
    assert(want == CS_FRAMES / CS_EVERY);
    /* classification */
    for (int i = 0; i < CS_W * CS_H; i++) px[i] = 0xff000000u;
    assert(cs_classify(px, CS_W * CS_H, &colour, &lo, &hi) == 1 && colour == 0);
    px[5] = 0xff010201u;             /* within 2 per channel: still one colour */
    assert(cs_classify(px, CS_W * CS_H, &colour, &lo, &hi) == 1);
    px[7] = 0xffc0c0c0u;
    assert(cs_classify(px, CS_W * CS_H, &colour, &lo, &hi) == 0 && lo == 0 && hi == 192);
    /* lines: first sample, a change, nothing while the same, the summary with the last sample */
    cs_reset();
    for (int i = 0; i < CS_W * CS_H; i++) px[i] = 0xff000000u;
    int samples = 0;
    assert(next_sample()); cs_feed(px, CS_W * CS_H, 1280, 800, line, sizeof line); samples++;
    puts(line);
    assert(strstr(line, "frame 0 (1280x800): the picture is one colour #000000 (black)"));
    assert(next_sample()); cs_feed(px, CS_W * CS_H, 1280, 800, line, sizeof line); samples++;
    assert(line[0] == 0);
    px[3] = 0xff4080c0u;
    assert(next_sample()); cs_feed(px, CS_W * CS_H, 1280, 800, line, sizeof line); samples++;
    puts(line);
    assert(strstr(line, "frame 60 (1280x800): the picture has content (luma"));
    while (next_sample()) { cs_feed(px, CS_W * CS_H, 1280, 800, line, sizeof line); samples++; }
    puts(line);
    assert(strstr(line, "first 3571 frames checked: 120 samples, one colour in 2, content in 118"));
    assert(samples == CS_FRAMES / CS_EVERY);
    puts("OK");
    return 0;
}
'''


class ContentSampleTest(unittest.TestCase):
    def test_cadence_classification_and_lines(self):
        cc = shutil.which(os.environ.get("CC", "cc"))
        if not cc:
            self.skipTest("a host C compiler is needed")
        with tempfile.TemporaryDirectory() as tmp:
            main = Path(tmp) / "main.c"
            main.write_text(MAIN)
            exe = Path(tmp) / "cs"
            build = subprocess.run([cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", str(SRC), str(main),
                                    str(SRC / "content_sample.c"), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("OK", run.stdout)
            self.assertIn("one colour in 2, content in 118", run.stdout)

    def test_the_frame_records_it_in_its_own_command_buffer_and_reads_after_its_fence(self):
        vk = (SRC / "vk_present.c").read_text()
        self.assertIn("if (!hdr_how) { cs_first = cs_want(); cs_black = bw_want(cs_now_ms); }", vk)
        self.assertIn("const struct vkp_image *cs_src = (cs_first || cs_black) ? cs_record(cmd, draws, n) : NULL;", vk)
        at_record = vk.index("cs_record(cmd, draws, n)")
        self.assertLess(at_record, vk.index("g_vk.EndCommandBuffer(cmd);", at_record))
        wait = vk.index("VkResult fr = timed_wait(g_fence, UINT64_MAX);")
        # read right after the frame's fence wait,
        # before anything else waits or submits
        at_read = vk.index("if (cs_src && fr == VK_SUCCESS && fence_submitted) cs_read(cs_src, cs_first, cs_black, cs_now_ms);")
        self.assertGreater(at_read, wait)
        between = vk[wait + 1:at_read]
        self.assertLess(len(between.splitlines()), 10)
        for call in ("timed_wait(", "QueueSubmit", "WaitForFences", "return"):
            self.assertNotIn(call, between.split("\n", 1)[1])
        self.assertIn("cs_reset();", vk[vk.index("void vkp_reset_first_frame(void) {"):][:120])
        self.assertIn("src/content_sample.c", (REPO / "app/src/main/cpp/waylandcomp/CMakeLists.txt").read_text())
        # one submit and one wait per frame as before: the sample adds none
        record = vk[vk.index("static const struct vkp_image *cs_record("):vk.index("static void cs_read(")]
        self.assertNotIn("QueueSubmit", record)
        self.assertNotIn("WaitForFences", record)


if __name__ == "__main__":
    unittest.main()
