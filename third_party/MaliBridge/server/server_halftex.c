/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * HALFTEX: on phones under 9 GB of RAM, big RGBA8/BGRA8 textures of a DXVK program past its first 256 MB of them are asked of the driver
 * at a fixed compression rate of 4 bits per component (VK_EXT_image_compression_control, FIXED_RATE_EXPLICIT 4BPC): half the memory.
 * Why: 8 GB phones' low-memory kills are big RGBA8 sets (a census of 17 killed players: Dark Deity 3.3-3.5 GB of sampled RGBA8,
 * Blasphemous 1.3-1.4 GB, NOexistenceN 0.95 GB). TEXCOMPRESS stores learned textures as ASTC from a game's SECOND start and skips pixel
 * art; this covers the first start and pixel art, beneath it (an image TEXCOMPRESS makes ASTC never reaches here as RGBA8).
 * Measured on a Mali-G720 r44p1 tablet (a probe): 0.46-0.50x size, uploads as fast as plain, real game art 51-69 dB (pixel-art
 * sprites 51 dB, no difference seen at 3-4x); BGRA8 with a format list was NOT compressed by that driver (counted as ignored). Half-size
 * textures on 8 GB phones are accepted, with a per-game Off.
 * Rules (halftex_core.h): RGBA8/BGRA8 UNORM/SRGB, 2D, optimal, 1 sample, usage within SAMPLED|TRANSFER, no flags but a twin-only mutable
 * list, no external memory, >= 64 KB, and the program's live such textures already >= 256 MB (the first 256 MB stay exact; 64 MB on a phone under 8 GB). vkd3d-proton,
 * Zink and every other engine: never (only a DXVK instance). Each made image is asked whether the rate was applied
 * (vkGetImageSubresourceLayout2EXT); a driver that ignored it HT_IGNORED_OFF times with none applied stops being asked (that device).
 * Uploads, part updates, copies and reads are the driver's own (fixed-rate images keep every usage the image was made with).
 * VKBRIDGE_HALFTEX=0 off (per game: preset/env), =1 forced on any RAM; unset: automatic under 9 GB. Needs the driver's extension
 * (server_instance.c enables it for this). Host tests (no driver with fixed rate): VKBRIDGE_TEST_HALFTEX=1 imitates a driver that applies
 * it (the struct is not passed down), =ignore one that ignores it.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "halftex_core.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HT_BUCKETS 4096
#define HT_REPORT_S 10.0
#define HT_MAX_DEV 4096

typedef struct ht_img { VkImage i; uint64_t bytes; int half; struct ht_img *next; } ht_img;

typedef struct ht_dev {
    vkb_srv_table *t;
    pthread_mutex_t lock;
    PFN_vkCreateImage create;
    PFN_vkDestroyImage destroy;
    PFN_vkGetImageSubresourceLayout2KHR layout2;
    int imitate;          /* 1 applies (test), 2 ignores (test) */
    int off;              /* stopped asking (ignored HT_IGNORED_OFF times, none applied) */
    uint64_t held;        /* live candidates' full-rate bytes */
    unsigned exact_mb;    /* VKBRIDGE_HALFTEX_EXACT_MB, else 256 (64 under 8 GB): a program's first so many MB of candidates stay exact */
    uint64_t half_bytes;  /* live half-rate images' full-rate bytes */
    unsigned n_half, n_exact, n_ignored, n_applied_total;
    uint64_t saved_total; /* bytes saved by every half-rate image made (full - half) */
    double last;
    unsigned said_half, said_exact, said_ignored;
    ht_img *b[HT_BUCKETS];
} ht_dev;

static ht_dev *devs[HT_MAX_DEV];
static unsigned ih(VkImage i) { uint64_t k = (uint64_t)(uintptr_t)i; k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return (unsigned)(k % HT_BUCKETS); }
static double ht_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }
static ht_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < HT_MAX_DEV ? devs[t->id] : NULL;
}

int vkb_halftex_wanted(void) { return ht_wanted(vkb_srv_env("VKBRIDGE_HALFTEX"), vkb_memtotal_mb()); }

static void classify(const VkImageCreateInfo *ci, ht_create *c)
{
    memset(c, 0, sizeof *c);
    c->format = ci->format, c->type = ci->imageType, c->tiling = ci->tiling, c->samples = ci->samples, c->usage = ci->usage;
    c->flags = ci->flags, c->w = ci->extent.width, c->h = ci->extent.height, c->depth = ci->extent.depth, c->layers = ci->arrayLayers;
    c->mips = ci->mipLevels;
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) c->ext_mem = 1;
        else if (p->sType == VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT) c->comp = 1;
        else if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            const VkImageFormatListCreateInfo *fl = (const VkImageFormatListCreateInfo *)p;
            int rgba = ci->format == 37 || ci->format == 43;
            c->fmt_list = 1, c->list_ok = fl->viewFormatCount > 0;
            for (uint32_t k = 0; k < fl->viewFormatCount; k++) {
                VkFormat f = fl->pViewFormats[k];
                if (!(rgba ? (f == 37 || f == 43) : (f == 44 || f == 50))) c->list_ok = 0;
            }
        }
    }
}

static void report(ht_dev *u, const char *when)
{
    VKB_INFO("halftex: device %u%s: %u texture(s) live at half rate (%.0f MB of RGBA8 held in about %.0f MB), %u made exact within the first "
             "%u MB, %.0f MB saved by every half-rate texture made so far; driver applied %u, ignored %u%s",
             u->t->id, when, u->n_half, u->half_bytes / 1048576.0, u->half_bytes / 2097152.0, u->n_exact, u->exact_mb,
             u->saved_total / 1048576.0, u->n_applied_total, u->n_ignored, u->off ? " (stopped asking: the driver ignores the rate)" : "");
}

static void maybe_report(ht_dev *u)
{
    double now = ht_now();
    if (now - u->last < HT_REPORT_S) return;
    if (u->n_half == u->said_half && u->n_exact == u->said_exact && u->n_ignored == u->said_ignored) return;
    u->last = now, u->said_half = u->n_half, u->said_exact = u->n_exact, u->said_ignored = u->n_ignored;
    report(u, "");
}

/* 1 applied, 0 ignored */
static int applied(ht_dev *u, VkDevice d, VkImage i)
{
    if (u->imitate) return u->imitate == 1;
    VkImageCompressionPropertiesEXT cp = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT};
    VkSubresourceLayout2KHR lay = {VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2_KHR, &cp};
    VkImageSubresource2KHR sub = {VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2_KHR, NULL, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0}};
    u->layout2(d, i, &sub, &lay);
    return (cp.imageCompressionFlags & VK_IMAGE_COMPRESSION_FIXED_RATE_EXPLICIT_EXT) &&
           (cp.imageCompressionFixedRateFlags & VK_IMAGE_COMPRESSION_FIXED_RATE_4BPC_BIT_EXT);
}

static VKAPI_ATTR VkResult VKAPI_CALL ht_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    ht_dev *u = cur();
    if (!u) return VK_ERROR_INITIALIZATION_FAILED;
    ht_create c;
    if (!ci) return u->create(d, ci, a, out);
    classify(ci, &c);
    if (!ht_candidate(&c)) return u->create(d, ci, a, out);
    uint64_t bytes = ht_bytes(&c);
    pthread_mutex_lock(&u->lock);
    int ask = !u->off && ht_past_exact_mb(u->held, u->exact_mb);
    pthread_mutex_unlock(&u->lock);
    VkResult r;
    VkImageCreateInfo ci2;
    VkImageCompressionFixedRateFlagsEXT rate = VK_IMAGE_COMPRESSION_FIXED_RATE_4BPC_BIT_EXT;
    VkImageCompressionControlEXT cc = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT, NULL, VK_IMAGE_COMPRESSION_FIXED_RATE_EXPLICIT_EXT, 1, &rate};
    if (ask && !u->imitate) {
        ci2 = *ci;
        cc.pNext = ci->pNext;
        ci2.pNext = &cc;
        r = u->create(d, &ci2, a, out);
        if (r != VK_SUCCESS) ask = 0, r = u->create(d, ci, a, out); /* a driver that refuses the struct: the image as asked */
    } else
        r = u->create(d, ci, a, out);
    if (r != VK_SUCCESS || !out || !*out) return r;
    int half = ask && applied(u, d, *out);
    ht_img *m = calloc(1, sizeof *m);
    pthread_mutex_lock(&u->lock);
    if (m) {
        m->i = *out, m->bytes = bytes, m->half = half;
        unsigned k = ih(*out);
        m->next = u->b[k], u->b[k] = m;
        u->held += bytes;
    }
    if (half) u->n_half++, u->n_applied_total++, u->half_bytes += bytes, u->saved_total += bytes / 2;
    else if (ask) {
        u->n_ignored++;
        if (!u->off && !u->n_applied_total && u->n_ignored >= HT_IGNORED_OFF) {
            u->off = 1;
            VKB_WARN("halftex: device %u: the driver ignored the fixed rate %u times and applied it never: not asked any more on this device",
                     u->t->id, u->n_ignored);
        }
    } else
        u->n_exact++;
    maybe_report(u);
    pthread_mutex_unlock(&u->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ht_DestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks *a)
{
    ht_dev *u = cur();
    if (!u) return;
    if (i) {
        pthread_mutex_lock(&u->lock);
        for (ht_img **pp = &u->b[ih(i)]; *pp; pp = &(*pp)->next)
            if ((*pp)->i == i) {
                ht_img *m = *pp;
                *pp = m->next;
                u->held -= m->bytes < u->held ? m->bytes : u->held;
                if (m->half) u->n_half--, u->half_bytes -= m->bytes < u->half_bytes ? m->bytes : u->half_bytes;
                free(m);
                break;
            }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy(d, i, a);
}

void vkb_halftex_device_init(vkb_srv_table *t)
{
    int w = vkb_halftex_wanted();
    if (!w || !t || t->id >= HT_MAX_DEV) return;
    const vkb_srv_table *inst = t->parent;
    if (!inst || !inst->dxvk) return; /* DXVK only: vkd3d-proton sizes its heaps before the image exists */
    if (!t->dt.vkCreateImage || !t->dt.vkDestroyImage) return;
    const char *tv = getenv("VKBRIDGE_TEST_HALFTEX");
    int imitate = tv && *tv ? (!strcmp(tv, "ignore") ? 2 : 1) : 0;
    PFN_vkGetImageSubresourceLayout2KHR layout2 = NULL;
    if (!imitate) {
        PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)vkb_gipa(t->instance, "vkGetDeviceProcAddr");
        if (gdpa) layout2 = (PFN_vkGetImageSubresourceLayout2KHR)gdpa(t->device, "vkGetImageSubresourceLayout2EXT");
        if (!layout2) {
            VKB_INFO("halftex: device %u: off (the driver has no VK_EXT_image_compression_control: no fixed-rate textures)", t->id);
            return;
        }
    }
    ht_dev *u = calloc(1, sizeof *u);
    if (!u) return;
    u->t = t, u->imitate = imitate, u->layout2 = layout2, u->last = ht_now(), u->exact_mb = ht_exact_mb(vkb_srv_env("VKBRIDGE_HALFTEX_EXACT_MB"), vkb_memtotal_mb());
    pthread_mutex_init(&u->lock, NULL);
    u->create = t->dt.vkCreateImage, t->dt.vkCreateImage = ht_CreateImage;
    u->destroy = t->dt.vkDestroyImage, t->dt.vkDestroyImage = ht_DestroyImage;
    devs[t->id] = u;
    VKB_INFO("halftex: device %u (%s): on (%s; RAM %llu MB): RGBA8/BGRA8 textures past the program's first %u MB of them are asked at a fixed "
             "rate of 4 bits per component (half the memory)%s; VKBRIDGE_HALFTEX=0 off",
             t->id, t->proc ? t->proc->comm : "?", w == 2 ? "automatic, under 9 GB of RAM" : "VKBRIDGE_HALFTEX", (unsigned long long)vkb_memtotal_mb(),
             u->exact_mb, imitate == 1 ? " [test: imitated driver that applies it]" : imitate == 2 ? " [test: imitated driver that ignores it]" : "");
}

void vkb_halftex_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= HT_MAX_DEV) return;
    ht_dev *u = devs[t->id];
    if (!u || u->t != t) return;
    devs[t->id] = NULL;
    if (u->n_applied_total || u->n_ignored || u->n_exact) report(u, " at its end");
    for (unsigned k = 0; k < HT_BUCKETS; k++)
        for (ht_img *m = u->b[k], *nx; m; m = nx) nx = m->next, free(m);
    pthread_mutex_destroy(&u->lock);
    free(u);
}
