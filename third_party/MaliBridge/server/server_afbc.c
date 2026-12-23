/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Never-UAV audit and AFBC recovery (Witcher 3 fps, 11-22).
 *
 * The Mali-G925 driver (r49) makes every image with STORAGE usage without framebuffer compression (AFBC) - the probe prints
 * 'storage: compression 0x4' - and vkd3d-proton gives STORAGE to every D3D12 resource allowed unordered access (UAV), used as one
 * or not. The Witcher 3 on a Mali-G925 tablet: its render targets are STORAGE and uncompressed, format 97 0 of 1442 with AFBC
 * (SA1), while its fps stays flat across GPU clocks at 96-99 % busy (memory-bound reading).
 *
 * Audit (always on; VKBRIDGE_UAV_AUDIT=0 turns it off; log only): every image made with STORAGE usage is counted by its
 * signature (format, extent, mips, layers, samples, usage, flags) with whether it ever got a STORAGE view (the view's
 * VkImageViewUsageCreateInfo, which vkd3d-proton gives every view with exactly its role, else the image's usage) and whether any
 * view had another format. A line per signature, costliest first (16 at most), when a signature came or its verdict changed (at
 * most every 10 s) and at device end: 'uav audit: ...'. A signature none of whose images got a STORAGE view never needed STORAGE.
 *
 * Recovery (VKBRIDGE_AFBC_RECOVER=1, a test switch, off unless asked for): learns per program in <cache dir>/afbc/<program>.txt
 * (merged across starts); from a later start on, a render target of a signature seen in >= VKBRIDGE_AFBC_RECOVER_MIN (1) earlier
 * starts and never with a STORAGE view is made without STORAGE, and without a chained 'compression DISABLED' request (vkd3d-proton's
 * Witcher 3 SSR workaround against a race between compression and UAV writes, which cannot happen without UAVs), so the driver
 * can compress it. =2 also drops MUTABLE_FORMAT (and its format list) where every view the signature ever got had the image's
 * own format. Only committed images (no ALIAS: a placed one's heap offset came from the STORAGE version's size), 2D, OPTIMAL,
 * colour attachments, with nothing chained but a format list, compression control or stencil usage. A STORAGE view (or, under
 * =2, a view of another format) asked of a stripped image is refused (VK_ERROR_FORMAT_NOT_SUPPORTED: vkd3d-proton leaves that
 * descriptor empty, that effect's writes are lost this session), logged once per image as 'AFBC recover: LATE ...', learned at
 * once (the file is rewritten) and later images of the signature keep STORAGE. A correct twin for a late UAV is not possible here:
 * SIMULTANEOUS resources stay in GENERAL layout without barriers between their render-target and UAV writes, and descriptors
 * already written hold the old view (design note, options c/d).
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define SIGS 2048
#define SIG_BUCKETS 4096
#define IMG_BUCKETS 4096
#define REPORT_S 10.0
#define LINES 16

typedef struct ua_key {
    uint32_t fmt, type, w, h, d, mips, layers, samples, usage, flags;
} ua_key;

typedef struct ua_sig {
    ua_key k;
    uint32_t made, live, uav, sviews, oviews, ofmt, stripped, comp, late;
    uint32_t p_sessions, p_made, p_uav, p_ofmt; /* from earlier starts (the learned file) */
    int next; /* bucket chain, -1 */
} ua_sig;

typedef struct ua_img {
    VkImage i;
    int sig;
    uint8_t got_storage, stripped, no_mutable, told;
    struct ua_img *next;
} ua_img;

typedef struct ua_dev {
    vkb_srv_table *t;
    pthread_mutex_t lock;
    ua_sig *sig; /* grown as signatures come (SIGS at most) */
    int nsig, cap, overflow;
    int bucket[SIG_BUCKETS];
    ua_img *imgs[IMG_BUCKETS];
    int recover, min_sessions;
    char path[700], prog[64];
    double last;
    int dirty, file_dirty;
    uint32_t made, stripped, comp, late, nomut;
    PFN_vkCreateImage create_img;
    PFN_vkDestroyImage destroy_img;
    PFN_vkCreateImageView create_view;
    PFN_vkGetImageSubresourceLayout2KHR layout2;
} ua_dev;

static ua_dev *devs[4096];
static ua_dev *last_dev;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static ua_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    ua_dev *u = t && t->id < 4096 ? devs[t->id] : NULL;
    return u ? u : __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
}

static unsigned hk(uint64_t k, unsigned buckets)
{
    k ^= k >> 31;
    k *= 0x9e3779b97f4a7c15ull;
    return (unsigned)(k >> 40) & (buckets - 1);
}

static unsigned key_hash(const ua_key *k)
{
    uint64_t h = 1469598103934665603ull;
    const uint32_t *p = (const uint32_t *)k;
    for (size_t i = 0; i < sizeof(*k) / 4; i++) h = (h ^ p[i]) * 1099511628211ull;
    return hk(h, SIG_BUCKETS);
}

/* Called with the lock held: the signature's index, made if new (-1 when the table is full). */
static int sig_get(ua_dev *u, const ua_key *k, int create)
{
    unsigned b = key_hash(k);
    for (int i = u->bucket[b]; i >= 0; i = u->sig[i].next)
        if (!memcmp(&u->sig[i].k, k, sizeof(*k))) return i;
    if (!create) return -1;
    if (u->nsig >= u->cap) {
        int cap = u->cap ? u->cap * 2 : 64;
        ua_sig *ns = u->nsig < SIGS ? realloc(u->sig, sizeof(ua_sig) * (size_t)(cap > SIGS ? SIGS : cap)) : NULL;
        if (!ns) {
            u->overflow++;
            return -1;
        }
        u->sig = ns;
        u->cap = cap > SIGS ? SIGS : cap;
    }
    int i = u->nsig++;
    memset(&u->sig[i], 0, sizeof(u->sig[i]));
    u->sig[i].k = *k;
    u->sig[i].next = u->bucket[b];
    u->bucket[b] = i;
    return i;
}

static ua_img *img_get(ua_dev *u, VkImage i)
{
    for (ua_img *e = u->imgs[hk((uint64_t)(uintptr_t)i, IMG_BUCKETS)]; e; e = e->next)
        if (e->i == i) return e;
    return NULL;
}

/* Bytes a texel, for the report's sizes only (4 for any format not listed). */
static uint32_t texel_bytes(uint32_t f)
{
    if (f >= VK_FORMAT_R8_UNORM && f <= VK_FORMAT_R8_SRGB) return 1;
    if (f >= VK_FORMAT_R8G8_UNORM && f <= VK_FORMAT_R8G8_SRGB) return 2;
    if (f >= VK_FORMAT_R16_UNORM && f <= VK_FORMAT_R16_SFLOAT) return 2;
    if (f >= VK_FORMAT_R16G16B16A16_UNORM && f <= VK_FORMAT_R16G16B16A16_SFLOAT) return 8;
    if (f >= VK_FORMAT_R32G32_UINT && f <= VK_FORMAT_R32G32_SFLOAT) return 8;
    if (f >= VK_FORMAT_R32G32B32A32_UINT && f <= VK_FORMAT_R32G32B32A32_SFLOAT) return 16;
    if (f == VK_FORMAT_D16_UNORM) return 2;
    if (f == VK_FORMAT_D32_SFLOAT_S8_UINT) return 8;
    return 4;
}

static double sig_mb(const ua_sig *s)
{
    double px = (double)s->k.w * s->k.h * (s->k.d ? s->k.d : 1) * (s->k.layers ? s->k.layers : 1) * (s->k.samples ? s->k.samples : 1);
    if (s->k.mips > 1) px *= 4.0 / 3.0;
    return px * texel_bytes(s->k.fmt) / 1048576.0;
}

/* never got a STORAGE view in this start nor (learned) in an earlier one */
static int never_uav(const ua_sig *s) { return !s->uav && !s->p_uav && !s->late; }

static int by_mb(const void *a, const void *b)
{
    const ua_sig *x = *(const ua_sig *const *)a, *y = *(const ua_sig *const *)b;
    double mx = sig_mb(x) * x->made, my = sig_mb(y) * y->made;
    return mx < my ? 1 : mx > my ? -1 : 0;
}

/* Called with the lock held. */
static void report(ua_dev *u, const char *when)
{
    ua_sig **order = u->nsig ? malloc(sizeof(*order) * (size_t)u->nsig) : NULL;
    int n = 0;
    if (!order) return;
    uint32_t imgs = 0, live = 0, never = 0;
    double mb = 0, never_mb = 0;
    for (int i = 0; i < u->nsig; i++) {
        ua_sig *s = &u->sig[i];
        if (!s->made) continue;
        order[n++] = s;
        imgs += s->made;
        live += s->live;
        mb += sig_mb(s) * s->made;
        if (never_uav(s)) {
            never += s->made;
            never_mb += sig_mb(s) * s->made;
        }
    }
    if (!n) {
        free(order);
        return;
    }
    qsort(order, (size_t)n, sizeof(order[0]), by_mb);
    VKB_INFO("uav audit device %u (%s) %s: %u images made with STORAGE (%u live) in %d signatures%s; %u of them (~%.0f of ~%.0f MB) never got a "
             "STORAGE view%s",
             u->t->id, u->prog, when, imgs, live, n, u->overflow ? " (table full: some not counted)" : "", never, never_mb, mb,
             u->recover ? "" : " (VKBRIDGE_AFBC_RECOVER=1 makes such render targets without STORAGE from the next start)");
    for (int j = 0; j < n && j < LINES; j++) {
        const ua_sig *s = order[j];
        char rec[160] = "";
        if (u->recover)
            snprintf(rec, sizeof(rec), "; earlier starts %u (made %u, %u with a STORAGE view); stripped %u (%u compressed), late %u", s->p_sessions,
                     s->p_made, s->p_uav, s->stripped, s->comp, s->late);
        VKB_INFO("  uav audit: fmt %u %ux%u%s mips %u layers %u samples %u usage 0x%x flags 0x%x%s: made %u (live %u, ~%.1f MB each), STORAGE views %u on "
                 "%u images, other views %u (%u of another format)%s%s",
                 s->k.fmt, s->k.w, s->k.h, s->k.type == VK_IMAGE_TYPE_3D ? "x3d" : "", s->k.mips, s->k.layers, s->k.samples, s->k.usage, s->k.flags,
                 (s->k.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? " rt" : "", s->made, s->live, sig_mb(s), s->sviews, s->uav, s->oviews, s->ofmt,
                 never_uav(s) ? " -> never UAV" : "", rec);
    }
    if (n > LINES) VKB_INFO("  uav audit: %d more signatures", n - LINES);
    free(order);
    if (u->recover)
        VKB_INFO("  AFBC recover (VKBRIDGE_AFBC_RECOVER=%d, learned from %s): %u images made without STORAGE (%u also without MUTABLE_FORMAT), %u of "
                 "them compressed%s, %u late views refused",
                 u->recover, u->path, u->stripped, u->nomut, u->comp, u->layout2 ? "" : " (not readable: no VK_EXT_image_compression_control)", u->late);
}

/* Called with the lock held: the learned file, earlier starts' counts plus this start's. */
static void write_file(ua_dev *u)
{
    if (!u->recover || !u->path[0]) return;
    char tmp[720];
    snprintf(tmp, sizeof(tmp), "%s.tmp", u->path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# MaliBridge AFBC recovery (server_afbc.c): fmt type w h d mips layers samples usage flags sessions made uav ofmt\n");
    for (int i = 0; i < u->nsig; i++) {
        const ua_sig *s = &u->sig[i];
        uint32_t ses = s->p_sessions + (s->made ? 1 : 0);
        if (!ses) continue;
        fprintf(f, "%u %u %u %u %u %u %u %u 0x%x 0x%x %u %u %u %u\n", s->k.fmt, s->k.type, s->k.w, s->k.h, s->k.d, s->k.mips, s->k.layers,
                s->k.samples, s->k.usage, s->k.flags, ses, s->p_made + s->made, s->p_uav + s->uav + s->late, s->p_ofmt + s->ofmt);
    }
    if (fclose(f) == 0) rename(tmp, u->path);
    u->file_dirty = 0;
}

static void load_file(ua_dev *u)
{
    FILE *f = fopen(u->path, "r");
    if (!f) return;
    char line[256];
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        ua_key k;
        uint32_t ses, made, uav, ofmt;
        if (line[0] == '#') continue;
        if (sscanf(line, "%u %u %u %u %u %u %u %u %x %x %u %u %u %u", &k.fmt, &k.type, &k.w, &k.h, &k.d, &k.mips, &k.layers, &k.samples, &k.usage,
                   &k.flags, &ses, &made, &uav, &ofmt) != 14)
            continue;
        int i = sig_get(u, &k, 1);
        if (i < 0) break;
        u->sig[i].p_sessions = ses;
        u->sig[i].p_made = made;
        u->sig[i].p_uav = uav;
        u->sig[i].p_ofmt = ofmt;
        n++;
    }
    fclose(f);
    VKB_INFO("device %u: AFBC recover: %d signatures learned from %s", u->t->id, n, u->path);
}

/* Called with the lock held. */
static void maybe_report(ua_dev *u)
{
    double now = now_s();
    if (now - u->last < REPORT_S) return;
    if (u->dirty) report(u, "so far");
    if (u->file_dirty) write_file(u);
    u->dirty = 0;
    u->last = now;
}

static int chain_known(const void *pnext)
{
    for (const VkBaseInStructure *p = pnext; p; p = p->pNext)
        if (p->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO && p->sType != VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT &&
            p->sType != VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO)
            return 0;
    return 1;
}

static int candidate(const VkImageCreateInfo *ci)
{
    const VkImageCreateFlags bad = VK_IMAGE_CREATE_ALIAS_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                                   VK_IMAGE_CREATE_SPARSE_ALIASED_BIT | VK_IMAGE_CREATE_DISJOINT_BIT | VK_IMAGE_CREATE_PROTECTED_BIT;
    return (ci->usage & VK_IMAGE_USAGE_STORAGE_BIT) && (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && ci->tiling == VK_IMAGE_TILING_OPTIMAL &&
           ci->imageType == VK_IMAGE_TYPE_2D && !(ci->flags & bad) && chain_known(ci->pNext);
}

static VKAPI_ATTR VkResult VKAPI_CALL ua_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    ua_dev *u = cur();
    if (!ci || !(ci->usage & VK_IMAGE_USAGE_STORAGE_BIT)) return u->create_img(d, ci, a, out);
    ua_key k = {(uint32_t)ci->format, (uint32_t)ci->imageType, ci->extent.width, ci->extent.height, ci->extent.depth, ci->mipLevels,
                ci->arrayLayers, (uint32_t)ci->samples, ci->usage, ci->flags};
    int strip = 0, no_mutable = 0;
    pthread_mutex_lock(&u->lock);
    int si = sig_get(u, &k, 1);
    if (u->recover && si >= 0 && candidate(ci)) {
        const ua_sig *s = &u->sig[si];
        strip = s->p_sessions >= (uint32_t)u->min_sessions && never_uav(s);
        no_mutable = strip && u->recover >= 2 && (ci->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && !s->ofmt && !s->p_ofmt;
    }
    pthread_mutex_unlock(&u->lock);
    VkResult r;
    if (strip) {
        /* the chain rebuilt with copies: compression DISABLED dropped, STORAGE out of the stencil usage, the format list only with MUTABLE */
        VkImageFormatListCreateInfo fl[2];
        VkImageCompressionControlEXT cc[2];
        VkImageStencilUsageCreateInfo su[2];
        int nfl = 0, ncc = 0, nsu = 0;
        const void *head = NULL;
        VkBaseOutStructure *tail = NULL;
#define LINK(p)                                                  \
    do {                                                         \
        ((VkBaseOutStructure *)(p))->pNext = NULL;               \
        if (tail) tail->pNext = (VkBaseOutStructure *)(p);       \
        else head = (p);                                         \
        tail = (VkBaseOutStructure *)(p);                        \
    } while (0)
        int ok = 1;
        for (const VkBaseInStructure *p = ci->pNext; p && ok; p = p->pNext) {
            if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
                if (no_mutable) continue;
                if (nfl == 2) ok = 0;
                else {
                    fl[nfl] = *(const VkImageFormatListCreateInfo *)p;
                    LINK(&fl[nfl]);
                    nfl++;
                }
            } else if (p->sType == VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT) {
                if (((const VkImageCompressionControlEXT *)p)->flags == VK_IMAGE_COMPRESSION_DISABLED_EXT) continue;
                if (ncc == 2) ok = 0;
                else {
                    cc[ncc] = *(const VkImageCompressionControlEXT *)p;
                    LINK(&cc[ncc]);
                    ncc++;
                }
            } else if (p->sType == VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO) {
                if (nsu == 2) ok = 0;
                else {
                    su[nsu] = *(const VkImageStencilUsageCreateInfo *)p;
                    su[nsu].stencilUsage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT;
                    LINK(&su[nsu]);
                    nsu++;
                }
            }
        }
#undef LINK
        if (ok) {
            VkImageCreateInfo c2 = *ci;
            c2.pNext = head;
            c2.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT;
            if (no_mutable) c2.flags &= ~(VkImageCreateFlags)(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT);
            r = u->create_img(d, &c2, a, out);
            if (r != VK_SUCCESS) { /* the driver refused the stripped image: the app's own */
                strip = no_mutable = 0;
                r = u->create_img(d, ci, a, out);
            }
        } else {
            strip = no_mutable = 0;
            r = u->create_img(d, ci, a, out);
        }
    } else
        r = u->create_img(d, ci, a, out);
    if (r != VK_SUCCESS) return r;
    int comp = 0;
    if (strip && u->layout2) {
        VkImageCompressionPropertiesEXT cp = {VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_PROPERTIES_EXT, NULL, 0, 0};
        VkSubresourceLayout2KHR l = {VK_STRUCTURE_TYPE_SUBRESOURCE_LAYOUT_2_KHR, &cp, {0}};
        VkImageSubresource2KHR sr = {VK_STRUCTURE_TYPE_IMAGE_SUBRESOURCE_2_KHR, NULL, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0}};
        u->layout2(d, *out, &sr, &l);
        comp = cp.imageCompressionFlags != VK_IMAGE_COMPRESSION_DISABLED_EXT;
    }
    ua_img *e = calloc(1, sizeof(*e));
    pthread_mutex_lock(&u->lock);
    if (si >= 0) {
        ua_sig *s = &u->sig[si];
        s->made++;
        s->live++;
        if (strip) {
            s->stripped++;
            s->comp += (uint32_t)comp;
            u->stripped++;
            u->comp += (uint32_t)comp;
            u->nomut += (uint32_t)no_mutable;
        }
        if (s->made == 1) u->file_dirty = u->dirty = 1; /* a new signature: worth a line; more images of a known one are not */
        u->made++;
    }
    if (e) {
        e->i = *out;
        e->sig = si;
        e->stripped = (uint8_t)strip;
        e->no_mutable = (uint8_t)no_mutable;
        unsigned b = hk((uint64_t)(uintptr_t)*out, IMG_BUCKETS);
        e->next = u->imgs[b];
        u->imgs[b] = e;
    }
    maybe_report(u);
    pthread_mutex_unlock(&u->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ua_DestroyImage(VkDevice d, VkImage x, const VkAllocationCallbacks *a)
{
    ua_dev *u = cur();
    if (x) {
        pthread_mutex_lock(&u->lock);
        for (ua_img **p = &u->imgs[hk((uint64_t)(uintptr_t)x, IMG_BUCKETS)]; *p; p = &(*p)->next)
            if ((*p)->i == x) {
                ua_img *dead = *p;
                *p = dead->next;
                if (dead->sig >= 0 && u->sig[dead->sig].live) u->sig[dead->sig].live--;
                free(dead);
                break;
            }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_img(d, x, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL ua_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    ua_dev *u = cur();
    if (!ci) return u->create_view(d, ci, a, out);
    pthread_mutex_lock(&u->lock);
    ua_img *e = img_get(u, ci->image);
    if (!e || e->sig < 0) {
        pthread_mutex_unlock(&u->lock);
        return u->create_view(d, ci, a, out);
    }
    ua_sig *s = &u->sig[e->sig];
    VkImageUsageFlags usage = s->k.usage; /* the app's, not the stripped image's */
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO) usage = ((const VkImageViewUsageCreateInfo *)p)->usage;
    int storage = (usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0, other = (uint32_t)ci->format != s->k.fmt;
    if (e->stripped && (storage || (other && e->no_mutable))) {
        if (!e->told) {
            e->told = 1;
            u->late++;
            if (storage) s->late++; /* learned as a UAV */
            else s->ofmt++;         /* learned as viewed in another format: MUTABLE kept */
            VKB_ERR("AFBC recover: LATE %s view (format %d) of image %p (fmt %u %ux%u usage 0x%x), made without %s from what earlier starts saw: "
                    "refused (that view's writes are lost this session); the signature keeps %s from now on and in later starts",
                    storage ? "STORAGE" : "other-format", (int)ci->format, (void *)ci->image, s->k.fmt, s->k.w, s->k.h, s->k.usage,
                    storage ? "STORAGE" : "MUTABLE_FORMAT", storage ? "STORAGE" : "MUTABLE_FORMAT");
            write_file(u);
            u->dirty = 1;
        }
        pthread_mutex_unlock(&u->lock);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    /* a line again only when a signature's verdict changes (its first STORAGE view, its first other-format view), not on view
     * counts: vkd3d-proton makes views all through play, and the lines go into every player's log */
    if (storage) {
        s->sviews++;
        if (!e->got_storage) {
            e->got_storage = 1;
            s->uav++;
            if (s->uav == 1) u->file_dirty = u->dirty = 1;
        }
    } else
        s->oviews++;
    if (other) {
        if (!s->ofmt) u->file_dirty = u->dirty = 1;
        s->ofmt++;
    }
    maybe_report(u);
    pthread_mutex_unlock(&u->lock);
    return u->create_view(d, ci, a, out);
}

int vkb_afbc_recover_wanted(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_AFBC_RECOVER");
    return v && *v && strcmp(v, "0") ? (atoi(v) >= 2 ? 2 : 1) : 0;
}

static void prog_name(const char *comm, char *out, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; comm && comm[i] && j + 1 < cap; i++) {
        char c = comm[i];
        out[j++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ? c : '_';
    }
    if (!j && cap > 7) {
        strcpy(out, "unknown");
        return;
    }
    out[j] = 0;
}

void vkb_afbc_device_init(vkb_srv_table *t)
{
    const char *off = vkb_srv_env("VKBRIDGE_UAV_AUDIT");
    if ((off && !strcmp(off, "0")) || t->id >= 4096 || !t->dt.vkCreateImage || !t->dt.vkDestroyImage || !t->dt.vkCreateImageView) return;
    ua_dev *u = calloc(1, sizeof(*u));
    if (!u) return;
    u->t = t;
    pthread_mutex_init(&u->lock, NULL);
    memset(u->bucket, 0xff, sizeof(u->bucket));
    u->last = now_s();
    prog_name(t->proc ? t->proc->comm : NULL, u->prog, sizeof(u->prog));
    u->recover = vkb_afbc_recover_wanted();
    if (u->recover) {
        const char *m = vkb_srv_env("VKBRIDGE_AFBC_RECOVER_MIN");
        u->min_sessions = m && atoi(m) > 0 ? atoi(m) : 1;
        const char *dir = vkb_pcache_dir();
        if (dir && vkb_cache_subdir("afbc") == 0) {
            snprintf(u->path, sizeof(u->path), "%s/afbc/%s.txt", dir, u->prog);
            load_file(u);
        } else {
            VKB_WARN("device %u: AFBC recover off (no cache dir to learn in)", t->id);
            u->recover = 0;
        }
        PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)vkb_gipa(t->instance, "vkGetDeviceProcAddr");
        if (gdpa) u->layout2 = (PFN_vkGetImageSubresourceLayout2KHR)gdpa(t->device, "vkGetImageSubresourceLayout2EXT");
    }
    u->create_img = t->dt.vkCreateImage;
    u->destroy_img = t->dt.vkDestroyImage;
    u->create_view = t->dt.vkCreateImageView;
    t->dt.vkCreateImage = ua_CreateImage;
    t->dt.vkDestroyImage = ua_DestroyImage;
    t->dt.vkCreateImageView = ua_CreateImageView;
    devs[t->id] = u;
    __atomic_store_n(&last_dev, u, __ATOMIC_RELEASE);
    if (u->recover)
        VKB_INFO("device %u: AFBC recover on (VKBRIDGE_AFBC_RECOVER=%d, %s; after %d earlier start(s) without a STORAGE view)", t->id, u->recover,
                 u->path, u->min_sessions);
}

void vkb_afbc_device_destroy(vkb_srv_table *t)
{
    if (t->id >= 4096 || !devs[t->id]) return;
    ua_dev *u = devs[t->id];
    pthread_mutex_lock(&u->lock);
    report(u, "at device end");
    write_file(u);
    if (t->dt.vkCreateImage == ua_CreateImage) t->dt.vkCreateImage = u->create_img;
    if (t->dt.vkDestroyImage == ua_DestroyImage) t->dt.vkDestroyImage = u->destroy_img;
    if (t->dt.vkCreateImageView == ua_CreateImageView) t->dt.vkCreateImageView = u->create_view;
    devs[t->id] = NULL;
    if (__atomic_load_n(&last_dev, __ATOMIC_ACQUIRE) == u) {
        ua_dev *other = NULL;
        for (int i = 0; i < 4096 && !other; i++) other = devs[i];
        __atomic_store_n(&last_dev, other, __ATOMIC_RELEASE);
    }
    for (int b = 0; b < IMG_BUCKETS; b++)
        for (ua_img *e = u->imgs[b], *n; e; e = n) {
            n = e->next;
            free(e);
        }
    pthread_mutex_unlock(&u->lock);
    /* Another thread may still be inside a hook holding u (as the profiler and the hang detector): the state is left. */
}
