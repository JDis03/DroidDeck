"""The corner of the game's picture the compositor copies for a program that asks for it (framecorner.c)."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SRC = REPO / 'app/src/main/cpp/waylandcomp/src'

TEST_MAIN = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "framecorner.h"

#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define XR24 FOURCC('X', 'R', '2', '4')
#define XB24 FOURCC('X', 'B', '2', '4')
#define MS 1000000LL

enum { W = 40, H = 30, STRIDE = 192, OFFSET = 64 };
static struct dmabuf_cpu cpu;
static int frame;

static uint8_t value(int x, int y) { return (uint8_t)(y * 31 + x); }

static struct framecorner *reader(const char *path, uint32_t mw, uint32_t mh, uint32_t magic, size_t extra) {
    const size_t len = sizeof(struct framecorner) + (size_t)mw * mh * 4 + extra;
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    int fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0 && ftruncate(fd, (off_t)len) == 0);
    struct framecorner *f = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(f != MAP_FAILED);
    close(fd);
    f->magic = magic; f->version = FRAMECORNER_VERSION; f->size = (uint32_t)len; f->max_w = mw; f->max_h = mh;
    assert(rename(tmp, path) == 0);
    return f;
}

static void publish(uint32_t format, uint64_t modifier, int64_t ms) {
    framecorner_publish(&cpu, frame, format, modifier, 1, OFFSET, STRIDE, W, H, ms * MS);
}

static void check(const struct framecorner *f, uint32_t w, uint32_t h) {
    assert(f->w == w && f->h == h && f->frame_w == W && f->frame_h == H && !(f->seq & 1));
    const uint8_t *px = (const uint8_t *)f + sizeof(*f);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w * 4; x++) assert(px[(size_t)y * w * 4 + x] == value((int)x, (int)y));
}

int main(int argc, char **argv) {
    assert(argc == 2);
    char path[512];
    setenv("XDG_RUNTIME_DIR", argv[1], 1);
    snprintf(path, sizeof(path), "%s/" FRAMECORNER_FILE, argv[1]);
    frame = memfd_create("frame", 0);
    uint8_t *buf = calloc(1, OFFSET + STRIDE * H);
    for (int y = 0; y < H; y++) for (int x = 0; x < W * 4; x++) buf[OFFSET + y * STRIDE + x] = value(x, y);
    assert(write(frame, buf, OFFSET + STRIDE * H) == OFFSET + STRIDE * H);

    /* nobody asks: the frame is not even mapped */
    publish(XR24, 0, 0);
    assert(!cpu.map);

    /* a reader's file is found within a second, and holds the corner */
    struct framecorner *f = reader(path, 16, 8, FRAMECORNER_MAGIC, 0);
    publish(XR24, 0, 500);
    assert(f->frames == 0);
    publish(XR24, 0, 1000);
    assert(f->frames == 1 && f->format == XR24);
    check(f, 16, 8);

    /* a reader that stops asking stops the copies; asking again starts them */
    publish(XR24, 0, 2900);
    assert(f->frames == 2);
    publish(XR24, 0, 3000);
    assert(f->frames == 2);
    f->beat++;
    publish(XB24, 0, 3100);
    assert(f->frames == 3 && f->format == XB24);

    /* tiled or 10-bit frames are left alone */
    f->beat++;
    publish(XR24, 0x0800000000000001ull, 3200);
    publish(FOURCC('X', 'B', '3', '0'), 0, 3200);
    assert(f->frames == 3);

    /* a new reader's file replaces the old one; more than the picture gives the picture */
    struct framecorner *g = reader(path, 64, 64, FRAMECORNER_MAGIC, 0);
    publish(XR24, 0, 4300);
    assert(g->frames == 1 && f->frames == 3);
    check(g, W, H);

    /* a header changed to more than the file holds writes nothing */
    g->beat++;
    g->max_w = 1024;
    publish(XR24, 0, 4400);
    assert(g->frames == 1);

    /* files that are not a reader's */
    struct framecorner *bad = reader(path, 16, 8, 0x1234, 0);
    publish(XR24, 0, 5500);
    assert(bad->frames == 0);
    bad = reader(path, 16, 8, FRAMECORNER_MAGIC, 4);
    publish(XR24, 0, 6600);
    assert(bad->frames == 0);

    /* the file is gone */
    f = reader(path, 16, 8, FRAMECORNER_MAGIC, 0);
    publish(XR24, 0, 7700);
    assert(f->frames == 1);
    unlink(path);
    f->beat++;
    publish(XR24, 0, 8800);
    assert(f->frames == 1);
    framecorner_reset();
    dmabuf_cpu_release(&cpu);
    puts("OK");
    return 0;
}
'''


class FrameCornerTest(unittest.TestCase):
    def test_copies_the_corner_only_while_asked(self):
        cc = shutil.which(os.environ.get('CC', 'cc'))
        if not cc:
            self.skipTest('A host C compiler is required')
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / 'main.c').write_text(TEST_MAIN)
            (tmp / 'rt').mkdir()
            exe = tmp / 'framecorner_test'
            build = subprocess.run([cc, '-std=gnu11', '-g', '-fsanitize=address,undefined', '-Wall', '-Wextra', '-Werror',
                                    '-I', str(SRC), str(tmp / 'main.c'), str(SRC / 'framecorner.c'),
                                    str(SRC / 'firstframe.c'), '-o', str(exe)], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe), str(tmp / 'rt')], capture_output=True, text=True, timeout=30,
                                 env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn('OK', run.stdout)

    def test_the_compositor_uses_it(self):
        compositor = (SRC / 'compositor.c').read_text()
        take = compositor[compositor.index('static void take_dmabuf('):]
        take = take[:take.index('\n}\n')]
        game = take[take.index('if (s == g_hud_surface && !is_steam_client_surface(s))'):]
        self.assertIn('framecorner_publish(&b->cpu, b->fd[0]', game)
        self.assertIn('src/framecorner.c', (REPO / 'app/src/main/cpp/waylandcomp/CMakeLists.txt').read_text())


if __name__ == '__main__':
    unittest.main()
