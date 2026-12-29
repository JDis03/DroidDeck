/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * TEXCOMPRESS stage 1a: the audit (learn) half. VKBRIDGE_TEX_COMPRESS=1 (or unset/auto on a phone under 9 GB RAM, tc_wanted; =0 off: then nothing here is wrapped).
 * Large RGBA8/BGRA8 textures (texcompress_core.h tc_candidate) are counted per signature; what would make storing one as ASTC 4x4
 * wrong is marked: read back or copied out (CopyImageToBuffer, Copy/Blit/Resolve source), written by a copy (Copy/Blit/Resolve
 * destination), uploaded at a place that is not on whole 4x4 blocks (unless it reaches the level's edge), a whole level uploaded
 * twice, or viewed with a format outside its UNORM/SRGB twin. Each start's first sight of a signature, and each new mark, is
 * APPENDED to <cache dir>/texcompress/<program>.txt and fsync'd at once (the players this is for are killed for low memory; an
 * at-exit write would never land). Stage 1b: the first usable upload of a signature's level 0 in a start is sampled from the
 * staging memory, read at the command buffer's submit through the server's own view (vkb_mem_cpu_view; read only, no cache
 * maintenance: a stale read only skews a count, and a mostly one-colour sample, as unwritten staging reads, is not used) for the pixel-art/text and noise shares
 * (texcompress_core.h). Stage 2 (apply): from a later start a signature tc_apply passes is CREATED as ASTC 4x4 (UNORM / SRGB, the
 * view formats mapped to the twin; BGRA8 stored as its bytes come, the views swap red and blue), its uploads, clears and copies in
 * encoded by the BC emulation's texels->ASTC encoder, what is read out of it decoded through a temporary RGBA8 image
 * (server_emu_bcn.c vkb_emu_tc_*). Anything an earlier start never showed (a read back, a write that is not a whole upload, a
 * second upload, a foreign view) is LATE: handled that way, logged once per kind and image, and learned at once (the signature
 * is made RGBA8 again from then on). VKBRIDGE_TEX_COMPRESS=learn: the audit only. Not with VKBRIDGE_TEX_MAXDIM (its dropped
 * levels renumber the uploads).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "texcompress_core.h"
#include "server_emu.h"

#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TC_SIGS 1024
#define TC_IMG_BUCKETS 4096
#define TC_REPORT_S 10.0
#define TC_LEVELS 32

typedef struct tc_entry {
    tc_sig s;
    tc_verdict past;   /* earlier starts (the learned file) */
    tc_verdict now;    /* this start */
    int seen_now;      /* this start's first sight was written */
    int sampled_now;   /* this start's content sample was written */
    int pending;       /* a sample waits for its command buffer's submit */
    int promised;      /* this start told a size query the ASTC size: every image of it is made ASTC from then on (a placed
                        * texture's heap slot is that size; a bigger image would overrun it), even after a LATE */
} tc_entry;

typedef struct tc_img {
    VkImage i;
    int e;                    /* entry index */
    uint32_t cls, w, h, mips;
    uint32_t full_levels;     /* bit per level: a whole-level upload came */
    int tc, bgra, srgb;       /* held as ASTC 4x4 (stage 2); BGRA8 (red and blue swapped in its blocks); sRGB */
    uint32_t told;            /* LATE kinds logged for it */
    struct tc_img *next;
} tc_img;

typedef struct tc_buf { VkBuffer b; VkDeviceMemory mem; VkDeviceSize off; struct tc_buf *next; } tc_buf;
/* a content sample waiting for its command buffer's submit */
typedef struct tc_pend { VkCommandBuffer cb; VkDeviceMemory mem; uint64_t start, pitch; uint32_t w, h; int e; } tc_pend;
#define TC_PEND 64
#define TC_BUF_BUCKETS 4096
#define TC_SAMPLE_BLOCKS 1024

typedef struct tc_dev {
    vkb_srv_table *t;
    pthread_mutex_t lock;
    tc_entry *e;
    int n, overflow;
    tc_img *imgs[TC_IMG_BUCKETS];
    tc_buf *bufs[TC_BUF_BUCKETS];
    uint64_t sampled, unusable;
    tc_pend pend[TC_PEND];
    uint32_t npend;
    char path[700], prog[64];
    double last;
    int dirty;
    uint64_t made, small, made_bytes;
    int apply;                /* stage 2: 1 on, 0 off (learn only, or the device cannot), 2 not asked yet (vkb_emu_tc_ready at the first) */
    const char *apply_why;
    uint64_t tc_made, tc_rgba, tc_astc, tc_uploads, tc_lost, late, late_lines;
    uint64_t ev_unaligned, ev_copyin, ev_clear;   /* events behind 'partial/written' (unaligned uploads, copied/blitted into) and clears */
    uint64_t promised;        /* signatures whose ASTC size a size query was told this start */
    uint32_t told_no;         /* 'not a candidate' lines written */
    PFN_vkCreateImage create_img;
    PFN_vkGetDeviceImageMemoryRequirements dev_reqs;
    PFN_vkDestroyImage destroy_img;
    PFN_vkCreateImageView create_view;
    PFN_vkCmdCopyBufferToImage cp_b2i;
    PFN_vkCmdCopyBufferToImage2 cp_b2i2;
    PFN_vkCmdCopyImageToBuffer cp_i2b;
    PFN_vkCmdCopyImageToBuffer2 cp_i2b2;
    PFN_vkCmdCopyImage cp_i2i;
    PFN_vkCmdCopyImage2 cp_i2i2;
    PFN_vkCmdBlitImage blit;
    PFN_vkCmdBlitImage2 blit2;
    PFN_vkCmdResolveImage resolve;
    PFN_vkCmdResolveImage2 resolve2;
    PFN_vkBindBufferMemory bind_buf;
    PFN_vkBindBufferMemory2 bind_buf2;
    PFN_vkDestroyBuffer destroy_buf;
    PFN_vkCmdClearColorImage clear;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
} tc_dev;

/* every device's stage-2 totals, for the report's Notes line (vkb_texcompress_summary) */
static uint64_t g_on, g_learned, g_clean, g_made, g_rgba, g_astc, g_uploads, g_late;
#define G_ADD(v, n) __atomic_add_fetch(&(v), (uint64_t)(n), __ATOMIC_RELAXED)

static tc_dev *devs[4096];
static tc_dev *last_dev;

static double tc_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }

static tc_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    tc_dev *u = t && t->id < 4096 ? devs[t->id] : NULL;
    return u ? u : __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
}

static unsigned ih(VkImage i) { uint64_t k = (uint64_t)(uintptr_t)i; k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return (unsigned)(k % TC_IMG_BUCKETS); }

static tc_img *img_get(tc_dev *u, VkImage i)
{
    for (tc_img *m = u->imgs[ih(i)]; m; m = m->next) if (m->i == i) return m;
    return NULL;
}

static int entry_get(tc_dev *u, const tc_sig *s, int create)
{
    for (int i = 0; i < u->n; i++) if (tc_sig_eq(&u->e[i].s, s)) return i;
    if (!create) return -1;
    if (u->n >= TC_SIGS) { u->overflow = 1; return -1; }
    memset(&u->e[u->n], 0, sizeof(u->e[u->n]));
    u->e[u->n].s = *s;
    return u->n++;
}

/* one verdict line, appended and fsync'd (delta: what this start just learned about the signature) */
static void append(tc_dev *u, const tc_sig *s, const tc_verdict *v)
{
    if (!u->path[0]) return;
    char line[256];
    tc_line(line, sizeof line, s, v);
    int fd = open(u->path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    ssize_t want = (ssize_t)strlen(line), got = write(fd, line, (size_t)want);
    if (got == want) fsync(fd);
    close(fd);
}

static void load_file(tc_dev *u)
{
    FILE *f = fopen(u->path, "r");
    if (!f) return;
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        tc_sig s; tc_verdict v;
        if (!tc_parse(line, &s, &v)) continue;
        int i = entry_get(u, &s, 1);
        if (i < 0) break;
        tc_merge(&u->e[i].past, &v);
        n++;
    }
    fclose(f);
    int clean = 0;
    for (int i = 0; i < u->n; i++) clean += tc_apply(&u->e[i].past);
    VKB_INFO("device %u: texcompress: %d verdict line(s), %d signature(s) learned from %s, %d clean", u->t->id, n, u->n, u->path, clean);
    G_ADD(g_learned, u->n);
    G_ADD(g_clean, clean);
}

/* a mark on the image's signature: in this start's verdict, and written at once the first time */
#define MARK(u, m, field) do { tc_entry *E_ = &(u)->e[(m)->e]; if (!E_->now.field) { E_->now.field = 1; \
    tc_verdict d_ = {0}; d_.field = 1; append((u), &E_->s, &d_); (u)->dirty = 1; } } while (0)

enum { LATE_READ, LATE_WRITE, LATE_PARTIAL, LATE_REUPLOAD, LATE_VIEW, LATE_CLEAR, LATE_BLIT_IN };
static const char *const late_name[] = {"read back or copied out", "written by a copy", "uploaded off whole 4x4 blocks", "a level uploaded again",
                                        "viewed in a foreign format", "cleared", "blitted or resolved into (skipped)"};

/* Something no earlier start showed, on an image held as ASTC: learned at once (late appended; this start's later images of the
 * signature are made RGBA8), logged once per kind and image (16 lines a device at most). */
static void late(tc_dev *u, tc_img *m, int kind)
{
    tc_entry *E = &u->e[m->e];
    if (!E->now.late) {
        E->now.late = 1;
        tc_verdict d = {0};
        d.late = 1;
        append(u, &E->s, &d);
    }
    u->late++, u->dirty = 1;
    G_ADD(g_late, 1);
    if (m->told & (1u << kind)) return;
    m->told |= 1u << kind;
    if (u->late_lines++ < 16)
        VKB_INFO("device %u: texcompress: LATE %s: an image held as ASTC (format %u %ux%u, %u level(s)); handled, and its signature is "
                 "stored RGBA8 from now on", u->t->id, late_name[kind], E->s.format, m->w, m->h, m->mips);
}

/* this start may still store the signature as ASTC: clean in earlier starts and nothing against it in this one */
static int sig_ok(const tc_entry *E)
{
    return tc_apply(&E->past) && !E->now.late && !E->now.readback && !E->now.partial && !E->now.reupload && !E->now.foreign_view;
}

static void report(tc_dev *u, const char *when)
{
    uint32_t rb = 0, pa = 0, ru = 0, fv = 0, cand = 0, clean = 0, sk = 0;
    for (int i = 0; i < u->n; i++) {
        const tc_entry *E = &u->e[i];
        if (!E->now.made) continue;
        cand++;
        rb += E->now.readback; pa += E->now.partial; ru += E->now.reupload; fv += E->now.foreign_view;
        sk += E->now.c.blocks && tc_skip(&E->now.c);
        clean += tc_apply(&E->past);
    }
    VKB_INFO("device %u: texcompress audit (%s): %llu candidate image(s) ~%.0f MB in %u signature(s) (%u clean in earlier starts), "
             "read back or copied %u, partial/written %u (events: %llu off-block uploads, %llu copied/blitted into; %llu clears, not a mark), "
             "re-uploaded %u, foreign view %u, pixel-art/text or noise %u; sampled %llu (unusable %llu); %llu small%s", u->t->id, when,
             (unsigned long long)u->made, u->made_bytes / 1048576.0, cand, clean, rb, pa, (unsigned long long)u->ev_unaligned,
             (unsigned long long)u->ev_copyin, (unsigned long long)u->ev_clear, ru, fv, sk, (unsigned long long)u->sampled,
             (unsigned long long)u->unusable, (unsigned long long)u->small,
             u->overflow ? " (signature table full)" : "");
    if (u->apply == 1)
        VKB_INFO("device %u: texcompress (%s): %llu image(s) stored as ASTC 4x4, %.0f MB where RGBA8 would take %.0f MB (saved %.0f MB); "
                 "%llu upload(s) encoded (%llu not written: no memory), LATE %llu; %llu signature(s) promised to size queries", u->t->id, when,
                 (unsigned long long)u->tc_made,
                 u->tc_astc / 1048576.0, u->tc_rgba / 1048576.0, (u->tc_rgba > u->tc_astc ? u->tc_rgba - u->tc_astc : 0) / 1048576.0,
                 (unsigned long long)u->tc_uploads, (unsigned long long)u->tc_lost, (unsigned long long)u->late,
                 (unsigned long long)u->promised);
    u->dirty = 0;
}

static void maybe_report(tc_dev *u)
{
    double t = tc_now();
    if (u->dirty && t - u->last >= TC_REPORT_S) { u->last = t; report(u, "10 s"); }
}

static int chain_ok(const void *pnext, tc_create *c)
{
    for (const VkBaseInStructure *s = pnext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            const VkImageFormatListCreateInfo *l = (const void *)s;
            c->n_view_formats = l->viewFormatCount;
            for (uint32_t i = 0; i < l->viewFormatCount && i < TC_MAX_VIEW_FORMATS; i++) c->view_formats[i] = (uint32_t)l->pViewFormats[i];
        } else if (s->sType == VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT) {
            /* vkd3d-proton chains it into every texture where the driver has it (Mali): framebuffer compression on or off says
             * nothing about an image held as ASTC (the ASTC create drops it, astc_info); the RGBA8 create keeps it as asked */
        } else return 0;   /* external memory, modifiers, ...: not ours to change */
    }
    return 1;
}

/* stage 2 at the first image it would apply to: can this device hold them as ASTC (and is the encoder built)? Asked outside the
 * lock (the encoder may build); images made meanwhile stay RGBA8. */
static int apply_ready(tc_dev *u)
{
    int want = 2;
    if (__atomic_load_n(&u->apply, __ATOMIC_ACQUIRE) != 2) return __atomic_load_n(&u->apply, __ATOMIC_ACQUIRE) == 1;
    if (!__atomic_compare_exchange_n(&u->apply, &want, 3, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    const char *why = vkb_emu_tc_ready(u->t->emu);
    u->apply_why = why;
    __atomic_store_n(&u->apply, why ? 0 : 1, __ATOMIC_RELEASE);
    if (why) VKB_WARN("device %u: texcompress: nothing is stored as ASTC: %s (the audit goes on)", u->t->id, why);
    else VKB_INFO("device %u: texcompress: storing learned textures as ASTC 4x4 from this start", u->t->id);
    return !why;
}

static uint64_t rgba_bytes(const tc_create *c)
{
    uint64_t b = 0;
    for (uint32_t m = 0; m < c->mips && m < 32; m++) {
        uint64_t w = c->w >> m ? c->w >> m : 1, h = c->h >> m ? c->h >> m : 1;
        b += w * h * 4 * c->layers;
    }
    return b;
}

static void classify(const VkImageCreateInfo *ci, tc_create *c, tc_sig *s)
{
    *c = (tc_create){ .format = (uint32_t)ci->format, .type = (uint32_t)ci->imageType, .tiling = (uint32_t)ci->tiling,
                      .samples = (uint32_t)ci->samples, .usage = ci->usage, .flags = ci->flags, .w = ci->extent.width,
                      .h = ci->extent.height, .d = ci->extent.depth, .mips = ci->mipLevels, .layers = ci->arrayLayers };
    c->external = !chain_ok(ci->pNext, c) || ci->extent.depth != 1;
    *s = (tc_sig){ c->format == 43 ? 37 : c->format == 50 ? 44 : c->format, c->w, c->h, c->mips, c->layers, c->usage, c->flags, tc_views_hash(c) };
}

/* the create info of the ASTC 4x4 image (fl / vf: storage for its format list) */
static void astc_info(const VkImageCreateInfo *ci, const tc_create *c, VkImageCreateInfo *ci2, VkImageFormatListCreateInfo *fl, VkFormat *vf)
{
    int srgb = c->format == 43 || c->format == 50;
    *ci2 = *ci;
    *fl = (VkImageFormatListCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, c->n_view_formats, vf };
    for (uint32_t i = 0; i < c->n_view_formats && i < TC_MAX_VIEW_FORMATS; i++)
        vf[i] = c->view_formats[i] == 43 || c->view_formats[i] == 50 ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK : VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
    ci2->pNext = c->n_view_formats ? fl : NULL;   /* chain_ok: only a format list (kept, mapped) or compression control (dropped) */
    ci2->format = srgb ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK : VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
}

/* stored as ASTC if made now: clean (and nothing against it this start), or already promised to a size query */
static int would_store(tc_dev *u, const tc_sig *s, int *promised)
{
    pthread_mutex_lock(&u->lock);
    int e = entry_get(u, s, 1);
    int p = e >= 0 && u->e[e].promised, ok = e >= 0 && (p || sig_ok(&u->e[e]));
    pthread_mutex_unlock(&u->lock);
    if (promised) *promised = p;
    return ok && apply_ready(u);
}

/* vkGetDeviceImageMemoryRequirements (vkd3d-proton sizes placed textures with it, before they exist): answered for the image as it
 * will be made. A clean signature gets the ASTC size, and is promised: its images are made ASTC for the rest of this start. */
static VKAPI_ATTR void VKAPI_CALL tc_GetDeviceImageMemoryRequirements(VkDevice d, const VkDeviceImageMemoryRequirements *info, VkMemoryRequirements2 *out)
{
    tc_dev *u = cur();
    const VkImageCreateInfo *ci = info ? info->pCreateInfo : NULL;
    if (ci && __atomic_load_n(&u->apply, __ATOMIC_ACQUIRE) != 0) {
        tc_create c;
        tc_sig s;
        classify(ci, &c, &s);
        if (tc_candidate(&c) == TC_OK && would_store(u, &s, NULL)) {
            VkImageCreateInfo ci2;
            VkImageFormatListCreateInfo fl;
            VkFormat vf[TC_MAX_VIEW_FORMATS];
            astc_info(ci, &c, &ci2, &fl, vf);
            VkDeviceImageMemoryRequirements i2 = *info;
            i2.pCreateInfo = &ci2;
            pthread_mutex_lock(&u->lock);
            int e = entry_get(u, &s, 1);
            if (e >= 0 && !u->e[e].promised) { u->e[e].promised = 1; u->promised++; u->dirty = 1; }
            pthread_mutex_unlock(&u->lock);
            u->dev_reqs(d, &i2, out);
            return;
        }
    }
    u->dev_reqs(d, info, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL tc_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    tc_dev *u = cur();
    if (!ci || !out) return u->create_img(d, ci, a, out);
    tc_create c;
    tc_sig s;
    classify(ci, &c, &s);
    int k = tc_candidate(&c), apply = 0, promised = 0;
    if (k == TC_OK && __atomic_load_n(&u->apply, __ATOMIC_ACQUIRE) != 0) apply = would_store(u, &s, &promised);
    int srgb = c.format == 43 || c.format == 50;
    VkResult r = VK_ERROR_UNKNOWN;
    if (apply) {
        VkImageCreateInfo ci2;
        VkImageFormatListCreateInfo fl;
        VkFormat vf[TC_MAX_VIEW_FORMATS];
        astc_info(ci, &c, &ci2, &fl, vf);
        r = u->create_img(d, &ci2, a, out);
        if (r != VK_SUCCESS && promised) {
            /* its size was promised: an RGBA8 image would overrun the slot the app made for it */
            VKB_ERR("texcompress: the driver refused a promised ASTC 4x4 image (%d) for format %u %ux%u: refused to the app", r, c.format, c.w, c.h);
            return r;
        }
        if (r != VK_SUCCESS) {
            VKB_ONCE(VKB_LOG_WARN, "texcompress: the driver refused an ASTC 4x4 image (%d) for format %u %ux%u: made as asked (logged once)",
                     r, c.format, c.w, c.h);
            apply = 0;
        }
    }
    if (!apply) r = u->create_img(d, ci, a, out);
    if (r != VK_SUCCESS) return r;
    uint64_t astc = 0;
    if (apply) {
        VkMemoryRequirements req = {0};
        u->t->dt.vkGetImageMemoryRequirements(d, *out, &req);
        astc = req.size;
        vkb_emu_tc_image(u->t->emu, *out);
    }
    if (k == TC_NO && tc_rgba_class(c.format) && c.type == 1 && (c.usage & 0x4) && __atomic_fetch_add(&u->told_no, 1, __ATOMIC_RELAXED) < 6) {
        /* why a sampled RGBA8/BGRA8 2D texture is not a candidate (the first few a device): usage, flags, view formats, chain */
        char ch[96] = "";
        int n = 0;
        for (const VkBaseInStructure *b = ci->pNext; b && n < (int)sizeof ch - 12; b = b->pNext) n += snprintf(ch + n, sizeof ch - (size_t)n, " %d", (int)b->sType);
        VKB_INFO("device %u: texcompress: not a candidate: format %u %ux%u, %u level(s), usage 0x%x, flags 0x%x, tiling %u, samples %u, "
                 "%u view format(s) [%u %u %u %u], chain:%s", u->t->id, c.format, c.w, c.h, c.mips, c.usage, c.flags, c.tiling, c.samples,
                 c.n_view_formats, c.view_formats[0], c.view_formats[1], c.view_formats[2], c.view_formats[3], ch[0] ? ch : " none");
    }
    pthread_mutex_lock(&u->lock);
    if (k == TC_SMALL) u->small++;
    if (k == TC_OK) {
        int e = entry_get(u, &s, 1);
        tc_img *m = e >= 0 ? calloc(1, sizeof *m) : NULL;
        if (m) {
            m->i = *out; m->e = e; m->cls = (uint32_t)tc_rgba_class(c.format); m->w = c.w; m->h = c.h; m->mips = c.mips;
            m->tc = apply; m->bgra = m->cls == 2; m->srgb = srgb;
            unsigned b = ih(*out); m->next = u->imgs[b]; u->imgs[b] = m;
            tc_entry *E = &u->e[e];
            E->now.made++;
            u->made++;
            u->made_bytes += (uint64_t)c.w * c.h * 4 * c.layers * 4 / 3;
            if (!E->seen_now) { E->seen_now = 1; tc_verdict one = { .sessions = 1, .made = 1 }; append(u, &E->s, &one); u->dirty = 1; }
            if (apply) {
                uint64_t rb = rgba_bytes(&c);
                u->tc_made++, u->tc_rgba += rb, u->tc_astc += astc, u->dirty = 1;
                G_ADD(g_made, 1), G_ADD(g_rgba, rb), G_ADD(g_astc, astc);
            }
        } else if (apply) {
            VKB_ONCE(VKB_LOG_ERROR, "texcompress: an image held as ASTC could not be tracked (no memory): its uploads will be wrong (logged once)");
        }
    }
    maybe_report(u);
    pthread_mutex_unlock(&u->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tc_DestroyImage(VkDevice d, VkImage x, const VkAllocationCallbacks *a)
{
    tc_dev *u = cur();
    if (x) {
        pthread_mutex_lock(&u->lock);
        tc_img **pp = &u->imgs[ih(x)];
        while (*pp && (*pp)->i != x) pp = &(*pp)->next;
        if (*pp) { tc_img *m = *pp; *pp = m->next; free(m); }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_img(d, x, a);
}

/* a view's swizzle of a BGRA8 texture held as ASTC (its blocks' red is the texture's blue) */
static VkComponentSwizzle swap_rb(VkComponentSwizzle c, VkComponentSwizzle self)
{
    if (c == VK_COMPONENT_SWIZZLE_IDENTITY) c = self;
    return c == VK_COMPONENT_SWIZZLE_R ? VK_COMPONENT_SWIZZLE_B : c == VK_COMPONENT_SWIZZLE_B ? VK_COMPONENT_SWIZZLE_R : c;
}

static VKAPI_ATTR VkResult VKAPI_CALL tc_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    tc_dev *u = cur();
    VkImageViewCreateInfo v2;
    int tc = 0;
    if (ci) {
        pthread_mutex_lock(&u->lock);
        tc_img *m = img_get(u, ci->image);
        if (m && (uint32_t)tc_rgba_class((uint32_t)ci->format) != m->cls) {
            MARK(u, m, foreign_view);
            if (m->tc) late(u, m, LATE_VIEW);
        }
        if (m && m->tc) {
            /* its blocks hold the app's bytes in order: the ASTC twin of the view's sRGB-ness; BGRA8 swaps red and blue back */
            tc = 1;
            v2 = *ci;
            v2.format = ci->format == VK_FORMAT_R8G8B8A8_SRGB || ci->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_ASTC_4x4_SRGB_BLOCK
                                                                                                    : VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
            if (m->bgra) {
                v2.components.r = swap_rb(ci->components.r, VK_COMPONENT_SWIZZLE_R);
                v2.components.g = swap_rb(ci->components.g, VK_COMPONENT_SWIZZLE_G);
                v2.components.b = swap_rb(ci->components.b, VK_COMPONENT_SWIZZLE_B);
                v2.components.a = swap_rb(ci->components.a, VK_COMPONENT_SWIZZLE_A);
            }
        }
        pthread_mutex_unlock(&u->lock);
    }
    return u->create_view(d, tc ? &v2 : ci, a, out);
}

static unsigned bh(VkBuffer b) { uint64_t k = (uint64_t)(uintptr_t)b; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ull; k ^= k >> 33; return (unsigned)(k % TC_BUF_BUCKETS); }

static void buf_bind(tc_dev *u, VkBuffer b, VkDeviceMemory mem, VkDeviceSize off)
{
    unsigned k = bh(b);
    for (tc_buf *x = u->bufs[k]; x; x = x->next) if (x->b == b) { x->mem = mem; x->off = off; return; }
    tc_buf *x = calloc(1, sizeof *x);
    if (!x) return;
    x->b = b; x->mem = mem; x->off = off; x->next = u->bufs[k]; u->bufs[k] = x;
}

/* level 0 of a tracked image uploaded from buffer b: its staging bytes sampled once per signature per start, when the command
 * buffer is submitted (the app has written and flushed them by then; on the host path the server's view of them is only current
 * from there). Read only through the server's own view (vkb_mem_cpu_view), no cache maintenance (a stale read only skews a count). */
static void sample_region(tc_dev *u, tc_img *m, VkCommandBuffer cb, VkBuffer b, const VkBufferImageCopy *r)
{
    tc_entry *E = &u->e[m->e];
    if (E->sampled_now || E->pending || r->imageSubresource.mipLevel != 0 || r->imageExtent.width < 16 || r->imageExtent.height < 16) return;
    tc_buf *x = u->bufs[bh(b)];
    while (x && x->b != b) x = x->next;
    if (!x) return;
    tc_pend *p = &u->pend[u->npend++ % TC_PEND];
    if (p->cb && u->e[p->e].pending) u->e[p->e].pending = 0;   /* the oldest, never submitted: dropped */
    uint32_t ew = r->imageExtent.width, eh = r->imageExtent.height;
    *p = (tc_pend){ cb, x->mem, (uint64_t)x->off + r->bufferOffset, (uint64_t)(r->bufferRowLength ? r->bufferRowLength : ew) * 4, ew, eh, m->e };
    E->pending = 1;
}

static void sample_now(tc_dev *u, tc_pend *p)
{
    tc_entry *E = &u->e[p->e];
    E->pending = 0;
    VkDeviceSize len = 0;
    const uint8_t *base = vkb_mem_cpu_view(u->t, p->mem, &len, NULL, NULL);
    uint64_t need = p->pitch * (p->h - 1) + (uint64_t)p->w * 4;
    if (!base || p->start >= len || need > len - p->start || E->sampled_now) return;
    uint64_t blocks = (uint64_t)(p->w / 4) * (p->h / 4);
    uint32_t stride = 1;
    while (blocks / ((uint64_t)stride * stride) > TC_SAMPLE_BLOCKS) stride++;
    tc_content k = {0};
    tc_sample(&k, base + p->start, p->w, p->h, (uint32_t)p->pitch, stride);
    if (!tc_sample_usable(&k)) { u->unusable++; return; }
    tc_visible(&k);
    E->sampled_now = 1;
    E->now.c.blocks += k.blocks; E->now.c.flat_hard += k.flat_hard; E->now.c.noise += k.noise;
    tc_verdict d = { .c = k };
    append(u, &E->s, &d);
    u->sampled++;
    u->dirty = 1;
}

static void submitted(tc_dev *u, VkCommandBuffer cb)
{
    uint32_t n = u->npend < TC_PEND ? u->npend : TC_PEND;
    for (uint32_t i = 0; i < n; i++)
        if (u->pend[i].cb == cb) { sample_now(u, &u->pend[i]); u->pend[i].cb = VK_NULL_HANDLE; }
}

static VKAPI_ATTR VkResult VKAPI_CALL tc_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    tc_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    for (uint32_t i = 0; si && i < n; i++)
        for (uint32_t j = 0; j < si[i].commandBufferCount; j++) submitted(u, si[i].pCommandBuffers[j]);
    pthread_mutex_unlock(&u->lock);
    return u->submit(q, n, si, f);
}

static VKAPI_ATTR VkResult VKAPI_CALL tc_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    tc_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    for (uint32_t i = 0; si && i < n; i++)
        for (uint32_t j = 0; j < si[i].commandBufferInfoCount; j++) submitted(u, si[i].pCommandBufferInfos[j].commandBuffer);
    pthread_mutex_unlock(&u->lock);
    return u->submit2(q, n, si, f);
}

/* an upload region: on whole 4x4 blocks (or up to the level's edge), and a whole level only once. On an image held as ASTC either
 * is LATE (handled: server_emu_bcn.c re-encodes the blocks around it / the level again). */
static void upload_region(tc_dev *u, tc_img *m, uint32_t level, VkOffset3D o, VkExtent3D e)
{
    uint32_t lw = m->w >> level ? m->w >> level : 1, lh = m->h >> level ? m->h >> level : 1;
    int aligned = o.x % 4 == 0 && o.y % 4 == 0 && (e.width % 4 == 0 || (uint32_t)o.x + e.width == lw) &&
                  (e.height % 4 == 0 || (uint32_t)o.y + e.height == lh);
    if (!aligned) {
        u->ev_unaligned++;
        MARK(u, m, partial);
        if (m->tc) late(u, m, LATE_PARTIAL);
    }
    if (o.x == 0 && o.y == 0 && e.width == lw && e.height == lh && level < TC_LEVELS) {
        if (m->full_levels & (1u << level)) {
            MARK(u, m, reupload);
            if (m->tc) late(u, m, LATE_REUPLOAD);
        }
        m->full_levels |= 1u << level;
    }
}

/* a read or write of a tracked image other than an upload; 1: it is held as ASTC (the caller routes the command) */
static int touch(tc_dev *u, VkImage i, int readback, int kind)
{
    tc_img *m = img_get(u, i);
    if (!m) return 0;
    if (!readback) u->ev_copyin++;
    if (readback) MARK(u, m, readback); else MARK(u, m, partial);
    if (m->tc) late(u, m, kind);
    return m->tc;
}

static int is_bgra(tc_dev *u, VkImage i)
{
    tc_img *m = img_get(u, i);
    return m && m->bgra;
}

static void encoded(tc_dev *u, int lost)
{
    pthread_mutex_lock(&u->lock);
    u->tc_uploads++, u->dirty = 1;
    if (lost > 0) u->tc_lost += (uint64_t)lost;
    pthread_mutex_unlock(&u->lock);
    G_ADD(g_uploads, 1);
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r)
{
    tc_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    tc_img *m = img_get(u, i);
    for (uint32_t k = 0; m && k < n; k++) { upload_region(u, m, r[k].imageSubresource.mipLevel, r[k].imageOffset, r[k].imageExtent); sample_region(u, m, cb, b, &r[k]); }
    int tc = m && m->tc;
    pthread_mutex_unlock(&u->lock);
    if (tc) { encoded(u, vkb_emu_tc_upload(u->t->emu, cb, b, i, l, n, r)); return; }
    u->cp_b2i(cb, b, i, l, n, r);
}

static VkBufferImageCopy *regions1(const VkBufferImageCopy2 *q, uint32_t n)
{
    VkBufferImageCopy *r = malloc((n ? n : 1) * sizeof *r);
    for (uint32_t k = 0; r && k < n; k++)
        r[k] = (VkBufferImageCopy){ q[k].bufferOffset, q[k].bufferRowLength, q[k].bufferImageHeight, q[k].imageSubresource, q[k].imageOffset, q[k].imageExtent };
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdCopyBufferToImage2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *info)
{
    tc_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    tc_img *m = info ? img_get(u, info->dstImage) : NULL;
    for (uint32_t k = 0; m && k < info->regionCount; k++) {
        const VkBufferImageCopy2 *q = &info->pRegions[k];
        upload_region(u, m, q->imageSubresource.mipLevel, q->imageOffset, q->imageExtent);
        VkBufferImageCopy r1 = { q->bufferOffset, q->bufferRowLength, q->bufferImageHeight, q->imageSubresource, q->imageOffset, q->imageExtent };
        sample_region(u, m, cb, info->srcBuffer, &r1);
    }
    int tc = m && m->tc;
    pthread_mutex_unlock(&u->lock);
    if (tc) {
        VkBufferImageCopy *r = regions1(info->pRegions, info->regionCount);
        encoded(u, r ? vkb_emu_tc_upload(u->t->emu, cb, info->srcBuffer, info->dstImage, info->dstImageLayout, info->regionCount, r)
                     : (int)info->regionCount);
        free(r);
        return;
    }
    u->cp_b2i2(cb, info);
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage i, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy *r)
{
    tc_dev *u = cur();
    pthread_mutex_lock(&u->lock); int tc = touch(u, i, 1, LATE_READ); pthread_mutex_unlock(&u->lock);
    if (tc) { vkb_emu_tc_read(u->t->emu, cb, i, l, b, n, r); return; }
    u->cp_i2b(cb, i, l, b, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdCopyImageToBuffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *info)
{
    tc_dev *u = cur();
    int tc = 0;
    if (info) { pthread_mutex_lock(&u->lock); tc = touch(u, info->srcImage, 1, LATE_READ); pthread_mutex_unlock(&u->lock); }
    if (tc) {
        VkBufferImageCopy *r = regions1(info->pRegions, info->regionCount);
        if (r) vkb_emu_tc_read(u->t->emu, cb, info->srcImage, info->srcImageLayout, info->dstBuffer, info->regionCount, r);
        free(r);
        return;
    }
    u->cp_i2b2(cb, info);
}

/* source / destination of a copy, blit or resolve: 1 / 2 bits when held as ASTC; bgra: the source is a BGRA8 one */
static int src_dst(tc_dev *u, VkImage s, VkImage d, int dkind, int *bgra)
{
    pthread_mutex_lock(&u->lock);
    int k = touch(u, s, 1, LATE_READ) | touch(u, d, 0, dkind) << 1;
    if (bgra) *bgra = is_bgra(u, s);
    pthread_mutex_unlock(&u->lock);
    return k;
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdCopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r)
{
    tc_dev *u = cur();
    int k = src_dst(u, s, d, LATE_WRITE, NULL);
    if (k & 1) { vkb_emu_tc_copy_out(u->t->emu, cb, s, sl, d, dl, n, r); return; }
    if (k & 2) { vkb_emu_tc_copy_in(u->t->emu, cb, s, sl, d, dl, n, r); return; }
    u->cp_i2i(cb, s, sl, d, dl, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2 *info)
{
    tc_dev *u = cur();
    int k = info ? src_dst(u, info->srcImage, info->dstImage, LATE_WRITE, NULL) : 0;
    if (k) {
        VkImageCopy *r = malloc((info->regionCount ? info->regionCount : 1) * sizeof *r);
        for (uint32_t i = 0; r && i < info->regionCount; i++) {
            const VkImageCopy2 *q = &info->pRegions[i];
            r[i] = (VkImageCopy){ q->srcSubresource, q->srcOffset, q->dstSubresource, q->dstOffset, q->extent };
        }
        if (r && (k & 1)) vkb_emu_tc_copy_out(u->t->emu, cb, info->srcImage, info->srcImageLayout, info->dstImage, info->dstImageLayout, info->regionCount, r);
        else if (r) vkb_emu_tc_copy_in(u->t->emu, cb, info->srcImage, info->srcImageLayout, info->dstImage, info->dstImageLayout, info->regionCount, r);
        free(r);
        return;
    }
    u->cp_i2i2(cb, info);
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdBlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r, VkFilter f)
{
    tc_dev *u = cur();
    int bgra = 0, k = src_dst(u, s, d, LATE_BLIT_IN, &bgra);
    if (k & 2) return;   /* a scaled write into blocks: not supported, skipped (LATE logged) */
    if (k & 1) { vkb_emu_tc_blit_out(u->t->emu, cb, s, sl, d, dl, n, r, f, bgra); return; }
    u->blit(cb, s, sl, d, dl, n, r, f);
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2 *info)
{
    tc_dev *u = cur();
    int bgra = 0, k = info ? src_dst(u, info->srcImage, info->dstImage, LATE_BLIT_IN, &bgra) : 0;
    if (k & 2) return;
    if (k & 1) {
        VkImageBlit *r = malloc((info->regionCount ? info->regionCount : 1) * sizeof *r);
        for (uint32_t i = 0; r && i < info->regionCount; i++) {
            const VkImageBlit2 *q = &info->pRegions[i];
            r[i] = (VkImageBlit){ q->srcSubresource, { q->srcOffsets[0], q->srcOffsets[1] }, q->dstSubresource, { q->dstOffsets[0], q->dstOffsets[1] } };
        }
        if (r) vkb_emu_tc_blit_out(u->t->emu, cb, info->srcImage, info->srcImageLayout, info->dstImage, info->dstImageLayout, info->regionCount, r,
                                   info->filter, bgra);
        free(r);
        return;
    }
    u->blit2(cb, info);
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdResolveImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve *r)
{
    tc_dev *u = cur();
    if (src_dst(u, s, d, LATE_BLIT_IN, NULL) & 2) return;   /* into an image held as ASTC: skipped (a sampled texture is never resolved into in practice) */
    u->resolve(cb, s, sl, d, dl, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdResolveImage2(VkCommandBuffer cb, const VkResolveImageInfo2 *info)
{
    tc_dev *u = cur();
    if (info && (src_dst(u, info->srcImage, info->dstImage, LATE_BLIT_IN, NULL) & 2)) return;
    u->resolve2(cb, info);
}

/* a clear colour as the 4 bytes the texture holds (UNORM, or sRGB-encoded; BGRA8: blue first) */
static uint32_t pack_clear(const VkClearColorValue *v, int srgb, int bgra)
{
    uint32_t b[4];
    for (int i = 0; i < 4; i++) {
        float x = v->float32[i];
        x = x < 0 ? 0 : x > 1 ? 1 : x;
        if (srgb && i < 3) x = x <= 0.0031308f ? x * 12.92f : 1.055f * powf(x, 1.0f / 2.4f) - 0.055f;
        b[i] = (uint32_t)(x * 255.0f + 0.5f);
    }
    if (bgra) { uint32_t t = b[0]; b[0] = b[2]; b[2] = t; }
    return b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24;
}

static VKAPI_ATTR void VKAPI_CALL tc_CmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n,
                                                       const VkImageSubresourceRange *rr)
{
    tc_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    tc_img *m = img_get(u, i);
    int tc = 0, srgb = 0, bgra = 0;
    if (m) {
        /* not a mark: DXVK clears a texture made without data before the game uploads it, and a clear of one held as ASTC is
         * exact (a one-colour fill encoded) - only counted */
        u->ev_clear++;
        if ((tc = m->tc)) srgb = m->srgb, bgra = m->bgra;
    }
    pthread_mutex_unlock(&u->lock);
    if (tc && c) { vkb_emu_tc_clear(u->t->emu, cb, i, l, pack_clear(c, srgb, bgra), n, rr); return; }
    u->clear(cb, i, l, c, n, rr);
}

static VKAPI_ATTR VkResult VKAPI_CALL tc_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory mem, VkDeviceSize off)
{
    tc_dev *u = cur();
    VkResult r = u->bind_buf(d, b, mem, off);
    if (r == VK_SUCCESS) { pthread_mutex_lock(&u->lock); buf_bind(u, b, mem, off); pthread_mutex_unlock(&u->lock); }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL tc_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *infos)
{
    tc_dev *u = cur();
    VkResult r = u->bind_buf2(d, n, infos);
    if (r == VK_SUCCESS && infos) {
        pthread_mutex_lock(&u->lock);
        for (uint32_t i = 0; i < n; i++) buf_bind(u, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
        pthread_mutex_unlock(&u->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tc_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a)
{
    tc_dev *u = cur();
    if (b) {
        pthread_mutex_lock(&u->lock);
        tc_buf **pp = &u->bufs[bh(b)];
        while (*pp && (*pp)->b != b) pp = &(*pp)->next;
        if (*pp) { tc_buf *x = *pp; *pp = x->next; free(x); }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_buf(d, b, a);
}

int vkb_texcompress_wanted(void)
{
    return tc_wanted(vkb_srv_env("VKBRIDGE_TEX_COMPRESS"), vkb_memtotal_mb());
}

/* The report's Notes line (server_report.c): 0 when the switch is off. */
int vkb_texcompress_summary(char *out, size_t cap)
{
    if (!__atomic_load_n(&g_on, __ATOMIC_RELAXED)) return 0;
    uint64_t rgba = __atomic_load_n(&g_rgba, __ATOMIC_RELAXED), astc = __atomic_load_n(&g_astc, __ATOMIC_RELAXED);
    snprintf(out, cap, "Texture compression (VKBRIDGE_TEX_COMPRESS, or auto under 9 GB RAM): %llu learned texture kind(s), %llu clean; %llu texture(s) "
             "stored as ASTC 4x4: %.0f MB where RGBA8 would take %.0f MB (saved %.0f MB); %llu upload(s) encoded; %llu late event(s) "
             "(handled, learned)", (unsigned long long)__atomic_load_n(&g_learned, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&g_clean, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&g_made, __ATOMIC_RELAXED),
             astc / 1048576.0, rgba / 1048576.0, (rgba > astc ? rgba - astc : 0) / 1048576.0,
             (unsigned long long)__atomic_load_n(&g_uploads, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&g_late, __ATOMIC_RELAXED));
    return 1;
}

static void prog_name(const char *comm, char *out, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; comm && comm[i] && j + 1 < cap; i++) {
        char c = comm[i];
        out[j++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ? c : '_';
    }
    if (!j && cap > 7) { strcpy(out, "unknown"); return; }
    out[j] = 0;
}

void vkb_texcompress_device_init(vkb_srv_table *t)
{
    if (!vkb_texcompress_wanted() || t->id >= 4096) return;
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateImage || !dt->vkDestroyImage || !dt->vkCreateImageView || !dt->vkCmdCopyBufferToImage || !dt->vkCmdCopyImageToBuffer ||
        !dt->vkCmdCopyImage || !dt->vkCmdBlitImage || !dt->vkCmdResolveImage) return;
    tc_dev *u = calloc(1, sizeof *u);
    if (u) u->e = calloc(TC_SIGS, sizeof *u->e);
    if (!u || !u->e) { if (u) free(u); return; }
    u->t = t;
    pthread_mutex_init(&u->lock, NULL);
    u->last = tc_now();
    {
        const char *v = vkb_srv_env("VKBRIDGE_TEX_COMPRESS"), *md = vkb_srv_env("VKBRIDGE_TEX_MAXDIM");
        u->apply = 2;
        if (v && !strcmp(v, "learn")) u->apply = 0, u->apply_why = "VKBRIDGE_TEX_COMPRESS=learn";
        else if (md && *md && strcmp(md, "0")) u->apply = 0, u->apply_why = "not with VKBRIDGE_TEX_MAXDIM";
        else if (!t->emu) u->apply = 0, u->apply_why = "no emulation layer on this device";
    }
    G_ADD(g_on, 1);
    prog_name(t->proc ? t->proc->comm : NULL, u->prog, sizeof u->prog);
    const char *dir = vkb_pcache_dir();
    if (dir && vkb_cache_subdir("texcompress") == 0) {
        snprintf(u->path, sizeof u->path, "%s/texcompress/%s.txt", dir, u->prog);
        load_file(u);
    } else {
        VKB_WARN("device %u: texcompress: no cache dir, this start is counted but not learned", t->id);
    }
    u->create_img = dt->vkCreateImage; dt->vkCreateImage = tc_CreateImage;
    if (dt->vkGetDeviceImageMemoryRequirements) { u->dev_reqs = dt->vkGetDeviceImageMemoryRequirements; dt->vkGetDeviceImageMemoryRequirements = tc_GetDeviceImageMemoryRequirements; }
    u->destroy_img = dt->vkDestroyImage; dt->vkDestroyImage = tc_DestroyImage;
    u->create_view = dt->vkCreateImageView; dt->vkCreateImageView = tc_CreateImageView;
    u->cp_b2i = dt->vkCmdCopyBufferToImage; dt->vkCmdCopyBufferToImage = tc_CmdCopyBufferToImage;
    u->cp_i2b = dt->vkCmdCopyImageToBuffer; dt->vkCmdCopyImageToBuffer = tc_CmdCopyImageToBuffer;
    u->cp_i2i = dt->vkCmdCopyImage; dt->vkCmdCopyImage = tc_CmdCopyImage;
    u->blit = dt->vkCmdBlitImage; dt->vkCmdBlitImage = tc_CmdBlitImage;
    u->resolve = dt->vkCmdResolveImage; dt->vkCmdResolveImage = tc_CmdResolveImage;
    if (dt->vkCmdCopyBufferToImage2) { u->cp_b2i2 = dt->vkCmdCopyBufferToImage2; dt->vkCmdCopyBufferToImage2 = tc_CmdCopyBufferToImage2; }
    if (dt->vkCmdCopyImageToBuffer2) { u->cp_i2b2 = dt->vkCmdCopyImageToBuffer2; dt->vkCmdCopyImageToBuffer2 = tc_CmdCopyImageToBuffer2; }
    if (dt->vkCmdCopyImage2) { u->cp_i2i2 = dt->vkCmdCopyImage2; dt->vkCmdCopyImage2 = tc_CmdCopyImage2; }
    if (dt->vkCmdBlitImage2) { u->blit2 = dt->vkCmdBlitImage2; dt->vkCmdBlitImage2 = tc_CmdBlitImage2; }
    if (dt->vkCmdResolveImage2) { u->resolve2 = dt->vkCmdResolveImage2; dt->vkCmdResolveImage2 = tc_CmdResolveImage2; }
    if (dt->vkCmdClearColorImage) { u->clear = dt->vkCmdClearColorImage; dt->vkCmdClearColorImage = tc_CmdClearColorImage; }
    if (dt->vkQueueSubmit) { u->submit = dt->vkQueueSubmit; dt->vkQueueSubmit = tc_QueueSubmit; }
    if (dt->vkQueueSubmit2) { u->submit2 = dt->vkQueueSubmit2; dt->vkQueueSubmit2 = tc_QueueSubmit2; }
    if (dt->vkBindBufferMemory && dt->vkDestroyBuffer) {
        u->bind_buf = dt->vkBindBufferMemory; dt->vkBindBufferMemory = tc_BindBufferMemory;
        u->destroy_buf = dt->vkDestroyBuffer; dt->vkDestroyBuffer = tc_DestroyBuffer;
        if (dt->vkBindBufferMemory2) { u->bind_buf2 = dt->vkBindBufferMemory2; dt->vkBindBufferMemory2 = tc_BindBufferMemory2; }
    }
    devs[t->id] = u;
    __atomic_store_n(&last_dev, u, __ATOMIC_RELEASE);
    int clean = 0;
    for (int i = 0; i < u->n; i++) clean += tc_apply(&u->e[i].past);
    char by[64];
    if (tc_wanted(vkb_srv_env("VKBRIDGE_TEX_COMPRESS"), vkb_memtotal_mb()) == 2)
        snprintf(by, sizeof by, "auto: RAM %llu MB", (unsigned long long)vkb_memtotal_mb());
    else snprintf(by, sizeof by, "VKBRIDGE_TEX_COMPRESS");
    VKB_INFO("device %u: texcompress on (%s; %s; %d signature(s) learned, %d clean%s%s; %s)", t->id, by,
             u->apply ? "learning, and storing the clean ones as ASTC 4x4" : "learning only", u->n, clean, u->apply ? "" : ": ",
             u->apply ? "" : u->apply_why, u->path[0] ? u->path : "no file");
}

void vkb_texcompress_device_destroy(vkb_srv_table *t)
{
    if (t->id >= 4096 || !devs[t->id]) return;
    tc_dev *u = devs[t->id];
    pthread_mutex_lock(&u->lock);
    report(u, "device end");
    pthread_mutex_unlock(&u->lock);
    vkb_dispatch *dt = &t->dt;
#define TC_UNWRAP(f, ours, saved) if (dt->f == ours) dt->f = u->saved
    TC_UNWRAP(vkCreateImage, tc_CreateImage, create_img);
    TC_UNWRAP(vkGetDeviceImageMemoryRequirements, tc_GetDeviceImageMemoryRequirements, dev_reqs);
    TC_UNWRAP(vkDestroyImage, tc_DestroyImage, destroy_img);
    TC_UNWRAP(vkCreateImageView, tc_CreateImageView, create_view);
    TC_UNWRAP(vkCmdCopyBufferToImage, tc_CmdCopyBufferToImage, cp_b2i);
    TC_UNWRAP(vkCmdCopyImageToBuffer, tc_CmdCopyImageToBuffer, cp_i2b);
    TC_UNWRAP(vkCmdCopyImage, tc_CmdCopyImage, cp_i2i);
    TC_UNWRAP(vkCmdBlitImage, tc_CmdBlitImage, blit);
    TC_UNWRAP(vkCmdResolveImage, tc_CmdResolveImage, resolve);
    TC_UNWRAP(vkCmdCopyBufferToImage2, tc_CmdCopyBufferToImage2, cp_b2i2);
    TC_UNWRAP(vkCmdCopyImageToBuffer2, tc_CmdCopyImageToBuffer2, cp_i2b2);
    TC_UNWRAP(vkCmdCopyImage2, tc_CmdCopyImage2, cp_i2i2);
    TC_UNWRAP(vkCmdBlitImage2, tc_CmdBlitImage2, blit2);
    TC_UNWRAP(vkCmdResolveImage2, tc_CmdResolveImage2, resolve2);
    TC_UNWRAP(vkBindBufferMemory, tc_BindBufferMemory, bind_buf);
    TC_UNWRAP(vkBindBufferMemory2, tc_BindBufferMemory2, bind_buf2);
    TC_UNWRAP(vkDestroyBuffer, tc_DestroyBuffer, destroy_buf);
    TC_UNWRAP(vkCmdClearColorImage, tc_CmdClearColorImage, clear);
    TC_UNWRAP(vkQueueSubmit, tc_QueueSubmit, submit);
    TC_UNWRAP(vkQueueSubmit2, tc_QueueSubmit2, submit2);
#undef TC_UNWRAP
    devs[t->id] = NULL;
    if (__atomic_load_n(&last_dev, __ATOMIC_ACQUIRE) == u) __atomic_store_n(&last_dev, NULL, __ATOMIC_RELEASE);
    for (int b = 0; b < TC_IMG_BUCKETS; b++) for (tc_img *m = u->imgs[b], *nx; m; m = nx) { nx = m->next; free(m); }
    for (int b = 0; b < TC_BUF_BUCKETS; b++) for (tc_buf *x = u->bufs[b], *nx; x; x = nx) { nx = x->next; free(x); }
    free(u->e);
    pthread_mutex_destroy(&u->lock);
    free(u);
}
