#define _POSIX_C_SOURCE 200809L
#include "framecorner.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define LOOK_NS 1000000000LL
#define SILENT_NS 2000000000LL

static struct {
    struct framecorner *map;
    size_t len;
    dev_t dev;
    ino_t ino;
    uint32_t beat;
    int64_t beat_ns, looked_ns;
    int looked;
} fc;

static void forget(void) {
    if (fc.map) munmap(fc.map, fc.len);
    fc.map = NULL;
    fc.len = 0;
    fc.dev = 0;
    fc.ino = 0;
}

void framecorner_reset(void) {
    forget();
    fc.looked = 0;
}

static int valid(const struct framecorner *f, size_t len) {
    return f->magic == FRAMECORNER_MAGIC && f->version == FRAMECORNER_VERSION && f->size == len &&
           f->max_w && f->max_h && f->max_w <= FRAMECORNER_MAX_W && f->max_h <= FRAMECORNER_MAX_H &&
           len == sizeof(*f) + (size_t)f->max_w * f->max_h * 4u;
}

static void look(int64_t now) {
    fc.looked = 1;
    fc.looked_ns = now;
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char path[512];
    if (!dir || snprintf(path, sizeof(path), "%s/" FRAMECORNER_FILE, dir) >= (int)sizeof(path)) return;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        forget();
        return;
    }
    if (st.st_dev == fc.dev && st.st_ino == fc.ino) return;
    forget();
    const int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    if (fstat(fd, &st) == 0) {
        /* kept also for a file that is not ours: not opened again every second */
        fc.dev = st.st_dev;
        fc.ino = st.st_ino;
        if (st.st_size > (off_t)sizeof(struct framecorner) &&
            st.st_size <= (off_t)(sizeof(struct framecorner) + FRAMECORNER_MAX_W * FRAMECORNER_MAX_H * 4u)) {
            void *p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (p != MAP_FAILED) {
                if (valid(p, (size_t)st.st_size)) {
                    fc.map = p;
                    fc.len = (size_t)st.st_size;
                    fc.beat = __atomic_load_n(&fc.map->beat, __ATOMIC_ACQUIRE);
                    fc.beat_ns = now;
                } else {
                    munmap(p, (size_t)st.st_size);
                }
            }
        }
    }
    close(fd);
}

static int copyable(uint32_t format, uint64_t modifier, int n_planes, int32_t w, int32_t h, uint32_t stride) {
    if (format == FOURCC('A', 'B', '2', '4') || format == FOURCC('X', 'B', '2', '4')) format = FOURCC('X', 'R', '2', '4');
    return dmabuf_cpu_copyable(format, modifier, n_planes, w, h, stride);
}

void framecorner_publish(struct dmabuf_cpu *cpu, int fd, uint32_t format, uint64_t modifier, int n_planes,
                         uint32_t offset, uint32_t stride, int32_t w, int32_t h, int64_t now) {
    if (!fc.looked || now - fc.looked_ns >= LOOK_NS) look(now);
    struct framecorner *f = fc.map;
    if (!f) return;
    const uint32_t beat = __atomic_load_n(&f->beat, __ATOMIC_ACQUIRE);
    if (beat != fc.beat) {
        fc.beat = beat;
        fc.beat_ns = now;
    } else if (now - fc.beat_ns >= SILENT_NS) {
        return;
    }
    /* the reader can write the header: its size is checked against the mapping every time */
    const uint32_t max_w = f->max_w, max_h = f->max_h;
    if (!max_w || !max_h || max_w > FRAMECORNER_MAX_W || max_h > FRAMECORNER_MAX_H ||
        sizeof(*f) + (size_t)max_w * max_h * 4u > fc.len) return;
    if (!copyable(format, modifier, n_planes, w, h, stride)) return;
    const uint8_t *px = dmabuf_cpu_pixels(cpu, fd, offset, stride, w, h);
    if (!px) return;
    const uint32_t cw = (uint32_t)w < max_w ? (uint32_t)w : max_w, ch = (uint32_t)h < max_h ? (uint32_t)h : max_h;
    uint8_t *out = (uint8_t *)f + sizeof(*f);
    const uint32_t seq = __atomic_load_n(&f->seq, __ATOMIC_RELAXED) | 1u;
    __atomic_store_n(&f->seq, seq, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    dmabuf_cpu_begin(fd);
    for (uint32_t y = 0; y < ch; y++) memcpy(out + (size_t)y * cw * 4u, px + (size_t)y * stride, (size_t)cw * 4u);
    dmabuf_cpu_end(fd);
    f->w = cw;
    f->h = ch;
    f->frame_w = (uint32_t)w;
    f->frame_h = (uint32_t)h;
    f->format = format;
    __atomic_store_n(&f->frames, f->frames + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&f->seq, seq + 1u, __ATOMIC_RELEASE);
}
