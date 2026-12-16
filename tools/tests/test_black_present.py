"""Black while presenting (BLACKDET 11-25): a session's frames reach the compositor, so 'a game drew frames' says healthy,
but the picture can stay black (sound only). content_sample.c now also samples the presented picture's 16x9 mean luma at most
every 5 s for the whole session and logs one '[present] black: N dark samples at R presents/s' after 3 dark samples in a
row (mean luma <= 2) at >= 10 presents/s, once per episode, and one recovery line when it ends."""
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

static uint32_t px[CS_W * CS_H];
static uint64_t now;
/* run one 5 s step: n presents, then a sample of the given pixel value; returns the line (or "") */
static const char *step(int presents, uint32_t v, int dt_ms) {
    static char line[256];
    for (int i = 0; i < CS_W * CS_H; i++) px[i] = v;
    for (int i = 0; i < presents; i++) bw_present();
    now += dt_ms;
    line[0] = 0;
    if (bw_want(now)) bw_feed(px, CS_W * CS_H, now, line, sizeof line);
    return line;
}

int main(void) {
    char line[256];
    bw_reset();
    now = 100000;
    assert(!bw_want(now));                       /* first call only starts the clock */
    /* at most every 5 s */
    for (int i = 0; i < 100; i++) bw_present();
    assert(!bw_want(now + 4999));
    assert(bw_want(now + 5000));
    bw_reset(); now = 100000; (void)bw_want(now);
    /* 3 dark samples at 30 presents/s -> one line on the third, none before, none after (one per episode) */
    assert(step(150, 0xff000000u, 5000)[0] == 0);
    assert(step(150, 0xff010101u, 5000)[0] == 0);   /* luma 1: dark */
    const char *l = step(150, 0xff000000u, 5000);
    puts(l);
    assert(strcmp(l, "black: 3 dark samples at 30 presents/s") == 0);
    assert(step(150, 0xff000000u, 5000)[0] == 0);
    assert(step(150, 0xff000000u, 5000)[0] == 0);
    /* a lit sample ends the episode: one recovery line */
    l = step(150, 0xff808080u, 5000);
    puts(l);
    assert(strstr(l, "black ended") && strstr(l, "5 dark samples"));
    assert(step(150, 0xff808080u, 5000)[0] == 0);
    /* a new episode logs again */
    step(150, 0xff000000u, 5000); step(150, 0xff000000u, 5000);
    assert(strstr(step(150, 0xff000000u, 5000), "black: 3 dark samples"));
    /* below 10 presents/s: not a black screen (menu idle, paused game): no line, streak reset */
    bw_reset(); now = 100000; (void)bw_want(now);
    for (int i = 0; i < 6; i++) assert(step(25, 0xff000000u, 5000)[0] == 0);   /* 5 presents/s */
    /* dark interrupted by a lit sample does not count as 3 in a row */
    bw_reset(); now = 100000; (void)bw_want(now);
    step(150, 0xff000000u, 5000); step(150, 0xff000000u, 5000); step(150, 0xff909090u, 5000);
    assert(step(150, 0xff000000u, 5000)[0] == 0);
    assert(step(150, 0xff000000u, 5000)[0] == 0);
    assert(strstr(step(150, 0xff000000u, 5000), "black: 3 dark samples"));
    /* mean luma, not one colour: a mostly black picture with a few bright texels (mean > 2) is not dark */
    bw_reset(); now = 100000; (void)bw_want(now);
    for (int k = 0; k < 4; k++) {
        for (int i = 0; i < CS_W * CS_H; i++) px[i] = 0xff000000u;
        for (int i = 0; i < 10; i++) px[i] = 0xffffffffu;      /* mean luma ~17 */
        for (int i = 0; i < 150; i++) bw_present();
        now += 5000; assert(bw_want(now)); bw_feed(px, CS_W * CS_H, now, line, sizeof line);
        assert(line[0] == 0);
    }
    puts("OK");
    return 0;
}
'''


class BlackPresentTest(unittest.TestCase):
    def test_episodes_and_rates(self):
        cc = shutil.which(os.environ.get("CC", "cc"))
        if not cc:
            self.skipTest("a host C compiler is needed")
        with tempfile.TemporaryDirectory() as tmp:
            main = Path(tmp) / "main.c"
            main.write_text(MAIN)
            exe = Path(tmp) / "bw"
            build = subprocess.run([cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", str(SRC), str(main),
                                    str(SRC / "content_sample.c"), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("OK", run.stdout)

    def test_wired_into_the_frame_and_logged_under_present(self):
        vk = (SRC / "vk_present.c").read_text()
        self.assertIn("bw_present();", vk)
        self.assertIn("bw_want(", vk)
        self.assertIn("bw_feed(", vk)
        self.assertIn('droiddeck_log("present", "%s", bline)', vk)
        # the sample rides the frame's own command buffer and fence like the first-frames check: no submit, no wait
        self.assertIn("bw_reset();", vk[vk.index("void vkp_reset_first_frame(void) {"):][:160])


if __name__ == "__main__":
    unittest.main()
