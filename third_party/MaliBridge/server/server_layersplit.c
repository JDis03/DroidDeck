/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * barrier_layers: Arm's driver smashes its own stack on an image barrier that changes the layout of more than 16 array layers.
 * Seen as the server's abort 'stack corruption detected (-fstack-protector)' inside vkCmdPipelineBarrier2: Silent Hill 2 on a
 * Mali-G720 r44p1 (3 of 3 runs at the same screen, libGLES_mali.so+0x8aa6fc) and on a Mali-G925 r49p1 (+0x9349d4). In both crash
 * lines the barrier was 1 image barrier that changes the layout, no pNext.
 * From the G720 r44p1 driver's disassembly (BuildId 697ca7dc63719382): the per-image-barrier helper of vkCmdPipelineBarrier2
 * (0x8aa470, frame 0x1f0) keeps a small vector with 16 inline 16-byte slots on its stack (sp+168..sp+424, canary at sp+424). Its fill
 * (0x8a9d00) takes the layer count from the barrier's range (0x8ca9a0: layerCount, or arrayLayers - baseArrayLayer for
 * VK_REMAINING_ARRAY_LAYERS) and stores one slot per layer whose per-layer driver record is set. It never checks the vector's
 * capacity, so a layout change over more than 16 such layers writes past the slots, over the canary, and __stack_chk_fail aborts.
 * The same fill is reached from other entry points that batch up to 16 barriers into one such vector (0x89d79c), so the sum over
 * one call is what counts there. The G925 r49p1 build has a __stack_chk_fail at the crash's return address too (0x9349d0).
 *
 * The fix, nearest the driver: in vkCmdPipelineBarrier2 (the helper runs per image barrier, 0x8a040c) an image barrier that changes the
 * layout (or the queue family) of more than 16 layers is cut into ranges of at most 16 in the same call; nothing else changes. In
 * vkCmdPipelineBarrier (whose entry batches 16 barriers into one fill, 0x89d79c) a call whose such barriers cover more than 16 layers
 * in all is sent as several calls of at most 16: the memory, buffer and the other image barriers in the first, the cut ones after. A barrier call's barriers are
 * unordered among themselves and transitions of disjoint layers are independent, so by the Vulkan specification the result is the
 * same. VK_REMAINING_ARRAY_LAYERS is resolved from the image's arrayLayers (kept per image at vkCreateImage). vkCmdWaitEvents2 is not
 * split (its dependency info must match its vkCmdSetEvent2's): such calls are counted and left as they are.
 * The cut arrays live in the replaying command buffer's own storage where Arm's driver defers barriers (SIMULTANEOUS_USE, the barrier
 * store, server_barrierpin.c), else in memory freed after the calls.
 * On by default on Mali (Arm's driver and vendor 0x13B5; Maleoon and other GPUs untouched); VKBRIDGE_BARRIER_LAYERS=0 turns it off,
 * =1 on anywhere, =<n> (2..256) on anywhere with n layers per call. A line at the first split, the totals when a device goes.
 * Cost: one pass over a barrier call's image barriers (a lookup only for VK_REMAINING_ARRAY_LAYERS); splits are rare.
 *
 * Imitation (host only, VKBRIDGE_TEST_LAYER_SLOTS=n): installed beneath the fix, it counts the layer slots Arm's driver would fill
 * (per image barrier in vkCmdPipelineBarrier2, per call in vkCmdPipelineBarrier); over n it logs 'test: layer_slots: ... over n' and aborts the server as the driver's canary does.
 * Its totals at the device's end ('test: layer_slots: device N: C call(s), S slot(s), most in one call M') show what reached it.
 * Our own code from the Vulkan specification and the driver's disassembly.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_MAX 16u
#define IMG_BUCKETS 1024

typedef struct img_rec {
    VkImage h;
    uint32_t layers, mips, w, h2, depth, type, fmt, usage, flags, said;
    struct img_rec *next;
} img_rec;

/* A device's images, made at its hook (8 KiB) and kept for its id's next device. Not a static table for every id: one of
 * 65536 x 8232 B, each lock set up at the first device, put ~256 MB of .bss in RAM for the whole session (host/bssdirty_test.sh). */
typedef struct ls_tab {
    pthread_mutex_t lock;
    img_rec *b[IMG_BUCKETS];
} ls_tab;
static ls_tab *imgs[VKB_MAX_TABLES];
static ls_tab *tab_of(uint32_t id) { return __atomic_load_n(&imgs[id], __ATOMIC_ACQUIRE); }

static PFN_vkCreateImage ci_next[VKB_MAX_TABLES];
static PFN_vkDestroyImage di_next[VKB_MAX_TABLES];
static PFN_vkCmdPipelineBarrier2 fix_b2_next[VKB_MAX_TABLES], imi_b2_next[VKB_MAX_TABLES];
static PFN_vkCmdPipelineBarrier fix_b1_next[VKB_MAX_TABLES], imi_b1_next[VKB_MAX_TABLES];
static PFN_vkCmdWaitEvents2 fix_we2_next[VKB_MAX_TABLES];
static uint32_t cap_of[VKB_MAX_TABLES], imi_cap[VKB_MAX_TABLES];
static uint64_t n_clamped[VKB_MAX_TABLES], n_merged[VKB_MAX_TABLES], n_cut_b2[VKB_MAX_TABLES], n_split[VKB_MAX_TABLES], n_calls_out[VKB_MAX_TABLES], n_max_slots[VKB_MAX_TABLES], n_we2_over[VKB_MAX_TABLES];
static uint64_t imi_calls[VKB_MAX_TABLES], imi_slots[VKB_MAX_TABLES], imi_most[VKB_MAX_TABLES];
static int said;

static uint32_t tid(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < VKB_MAX_TABLES ? t->id : 0;
}

static unsigned bucket(VkImage h)
{
    uint64_t v = (uint64_t)(uintptr_t)h;
    v ^= v >> 29;
    v *= 0x9E3779B97F4A7C15ull;
    return (unsigned)(v >> 40) % IMG_BUCKETS;
}

static uint32_t image_layers(uint32_t id, VkImage h)
{
    uint32_t n = 0;
    ls_tab *T = tab_of(id);
    if (!T) return 0;
    pthread_mutex_lock(&T->lock);
    for (img_rec *r = T->b[bucket(h)]; r; r = r->next)
        if (r->h == h) {
            n = r->layers;
            break;
        }
    pthread_mutex_unlock(&T->lock);
    return n;
}

static VKAPI_ATTR VkResult VKAPI_CALL ls_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    uint32_t id = tid();
    VkResult r = ci_next[id](d, ci, a, out);
    ls_tab *T = tab_of(id);
    if (r != VK_SUCCESS || !ci || !out || !*out || !T) return r;
    img_rec *n = malloc(sizeof(*n));
    if (!n) return r;
    memset(n, 0, sizeof(*n));
    n->h = *out;
    n->layers = ci->arrayLayers;
    n->mips = ci->mipLevels, n->w = ci->extent.width, n->h2 = ci->extent.height;
    n->fmt = (uint32_t)ci->format, n->usage = ci->usage, n->flags = ci->flags;
    n->depth = ci->extent.depth, n->type = (uint32_t)ci->imageType;
    unsigned b = bucket(*out);
    pthread_mutex_lock(&T->lock);
    n->next = T->b[b];
    T->b[b] = n;
    pthread_mutex_unlock(&T->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL ls_DestroyImage(VkDevice d, VkImage h, const VkAllocationCallbacks *a)
{
    uint32_t id = tid();
    ls_tab *T = tab_of(id);
    if (h && T) {
        img_rec *gone = NULL;
        pthread_mutex_lock(&T->lock);
        for (img_rec **pp = &T->b[bucket(h)]; *pp; pp = &(*pp)->next)
            if ((*pp)->h == h) {
                gone = *pp;
                *pp = gone->next;
                break;
            }
        pthread_mutex_unlock(&T->lock);
        free(gone);
    }
    di_next[id](d, h, a);
}

/* The layers the driver's fill takes slots for: those of a barrier that changes the layout or the queue family; VK_REMAINING
 * resolved from the image (an unknown image: its whole count is not known, taken as the cap so the call is cut around it). */
static uint32_t slots_of(uint32_t id, VkImageLayout o, VkImageLayout n, uint32_t sq, uint32_t dq, VkImage img,
                         const VkImageSubresourceRange *r, uint32_t cap, uint32_t *count)
{
    if (o == n && sq == dq) return 0;
    uint32_t c = r->layerCount;
    if (c == VK_REMAINING_ARRAY_LAYERS) {
        uint32_t L = image_layers(id, img);
        c = L > r->baseArrayLayer ? L - r->baseArrayLayer : (L ? 0 : cap);
    }
    if (count) *count = c;
    return c;
}

#define DIAG_MAX 24
static unsigned diag_n;

/* The first DIAG_MAX images a cut touches, one line each: which images the driver's 16 slots overflowed on */
static void diag_image(uint32_t id, VkImage h, VkImageLayout o, VkImageLayout nl, const VkImageSubresourceRange *r, uint32_t count)
{
    if (__atomic_load_n(&diag_n, __ATOMIC_RELAXED) >= DIAG_MAX) return;
    img_rec c;
    int found = 0;
    ls_tab *T = tab_of(id);
    if (!T) return;
    pthread_mutex_lock(&T->lock);
    for (img_rec *x = T->b[bucket(h)]; x; x = x->next)
        if (x->h == h) {
            found = !x->said;
            x->said = 1;
            c = *x;
            break;
        }
    pthread_mutex_unlock(&T->lock);
    if (!found || __atomic_add_fetch(&diag_n, 1, __ATOMIC_RELAXED) > DIAG_MAX) return;
    VKB_INFO("barrier_layers: device %u: cut image %#llx: format %u %ux%u mips %u layers %u usage %#x flags %#x; layout %u -> %u, aspect %#x, "
             "mips %u+%u, layers %u+%u (%u)", id, (unsigned long long)(uintptr_t)h, c.fmt, c.w, c.h2, c.mips, c.layers, c.usage, c.flags, o, nl,
             r->aspectMask, r->baseMipLevel, r->levelCount, r->baseArrayLayer, r->layerCount, count);
}

/* The pieces the cut makes: n2 image barriers in all (the unchanged ones whole, the others in ranges of at most cap layers) */
#define PIECES(N, CNT, CAP) ((N) + (CNT) / (CAP) + 1)

static void say_first(uint32_t id, const char *fn, uint32_t slots, uint32_t calls, uint32_t cap)
{
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        VKB_INFO("barrier_layers: device %u: a %s changing %u array layers sent as %u calls of at most %u layers (Arm's driver "
                 "overflows its stack past 16; VKBRIDGE_BARRIER_LAYERS=0 sends it whole)", id, fn, slots, calls, cap);
}

static void note(uint32_t id, uint64_t slots, uint32_t calls)
{
    __atomic_add_fetch(&n_split[id], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&n_calls_out[id], calls, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&n_max_slots[id], __ATOMIC_RELAXED);
    while (slots > m && !__atomic_compare_exchange_n(&n_max_slots[id], &m, slots, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

/* The cut of the image barriers of one call (generic over the two struct types through these macros): out[] gets, in order, the
 * barriers that take no slots, then the pieces; brk[k] is where call k's pieces end in out[] (call 0 also has the zero-slot ones). */
#define CUT_BODY(T, IN, NIN, OUT, BRK, NCALLS, CAP, ID)                                                                              \
    do {                                                                                                                             \
        uint32_t o_ = 0, room_ = (CAP);                                                                                              \
        for (uint32_t i_ = 0; i_ < (NIN); i_++) {                                                                                    \
            const T *b_ = &(IN)[i_];                                                                                                 \
            if (!slots_of((ID), b_->oldLayout, b_->newLayout, b_->srcQueueFamilyIndex, b_->dstQueueFamilyIndex, b_->image,         \
                          &b_->subresourceRange, (CAP), NULL))                                                                       \
                (OUT)[o_++] = *b_;                                                                                                   \
        }                                                                                                                            \
        (NCALLS) = 0;                                                                                                                \
        for (uint32_t i_ = 0; i_ < (NIN); i_++) {                                                                                    \
            const T *b_ = &(IN)[i_];                                                                                                 \
            uint32_t cnt_ = 0;                                                                                                       \
            if (!slots_of((ID), b_->oldLayout, b_->newLayout, b_->srcQueueFamilyIndex, b_->dstQueueFamilyIndex, b_->image,         \
                          &b_->subresourceRange, (CAP), &cnt_))                                                                      \
                continue;                                                                                                            \
            uint32_t base_ = b_->subresourceRange.baseArrayLayer, left_ = cnt_;                                                      \
            int whole_ = b_->subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS && cnt_ <= room_;                             \
            while (left_) {                                                                                                          \
                if (!room_) {                                                                                                        \
                    (BRK)[(NCALLS)++] = o_;                                                                                          \
                    room_ = (CAP);                                                                                                   \
                }                                                                                                                    \
                uint32_t k_ = left_ < room_ ? left_ : room_;                                                                         \
                (OUT)[o_] = *b_;                                                                                                     \
                if (!whole_) {                                                                                                       \
                    (OUT)[o_].subresourceRange.baseArrayLayer = base_;                                                               \
                    (OUT)[o_].subresourceRange.layerCount = k_;                                                                      \
                }                                                                                                                    \
                o_++;                                                                                                                \
                base_ += k_, left_ -= k_, room_ -= k_;                                                                               \
            }                                                                                                                        \
        }                                                                                                                            \
        (BRK)[(NCALLS)++] = o_;                                                                                                      \
    } while (0)

static void *take(VkCommandBuffer cb, size_t n, int *owned)
{
    void *p = vkb_bstore_replay_alloc(cb, n);
    *owned = !p;
    return p ? p : malloc(n);
}

/* A range past the image's own layers (a 3D image's slices given as layers: vkd3d-proton named layers 0+96 of a 27x15x96 3D image
 * in Silent Hill 2, which only VK_KHR_maintenance9 allows and the driver lacks): Arm's fill reads the per-layer records of every layer
 * in the range, past the end of the image's own (one for a 3D image), takes garbage for set ones and writes command-stream work to
 * offset-only addresses (the X820's 'TRANSLATION_FAULT ... Write, Command Stream Frontend' at 0x19500 / 0x100000000), or overflows its
 * 16 slots. Clamped to the image's layers: for a 3D image layer 0, count 1 = the whole image, as Vulkan 1.3 defines its range. */
static int clamp_range(uint32_t id, VkImage h, VkImageSubresourceRange *r)
{
    if (r->layerCount == 1 && r->baseArrayLayer == 0) return 0;
    uint32_t L = image_layers(id, h);
    if (!L) return 0;
    uint32_t c = r->layerCount == VK_REMAINING_ARRAY_LAYERS ? (r->baseArrayLayer < L ? L - r->baseArrayLayer : 0) : r->layerCount;
    if (r->baseArrayLayer < L && r->baseArrayLayer + (uint64_t)c <= L) return 0;
    uint32_t base = r->baseArrayLayer < L ? r->baseArrayLayer : L - 1;
    r->baseArrayLayer = base;
    r->layerCount = L - base;
    return 1;
}

static int same_sub(const VkImageMemoryBarrier2 *a, const VkImageMemoryBarrier2 *b)
{
    return a->image == b->image && !memcmp(&a->subresourceRange, &b->subresourceRange, sizeof(a->subresourceRange));
}

/* vkCmdPipelineBarrier2: Arm's helper runs once per image barrier (0x8a040c: stride 0x60, the VkDependencyInfo's count), each with
 * its own 16 slots, so only a single image barrier over the cap overflows. Such a barrier is cut into ranges of at most cap layers
 * IN THE SAME CALL (one more image barrier per range; a call's barriers are unordered among themselves); every other barrier and the
 * call itself stay as they were. (v1, 12-06 08:5x, cut whole calls by their sum and changed 10204 calls in one SH2 session.) */
static VKAPI_ATTR void VKAPI_CALL ls_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    uint32_t id = tid();
    PFN_vkCmdPipelineBarrier2 next = fix_b2_next[id];
    uint32_t cap = cap_of[id];
    if (!d || d->imageMemoryBarrierCount == 0 || !d->pImageMemoryBarriers) {
        next(cb, d);
        return;
    }
    uint64_t pieces = 0, most = 0, cut = 0, clamped = 0;
    for (uint32_t i = 0; i < d->imageMemoryBarrierCount; i++) {
        VkImageMemoryBarrier2 b = d->pImageMemoryBarriers[i];
        clamped += (uint64_t)clamp_range(id, b.image, &b.subresourceRange);
        uint32_t s = slots_of(id, b.oldLayout, b.newLayout, b.srcQueueFamilyIndex, b.dstQueueFamilyIndex, b.image, &b.subresourceRange, cap, NULL);
        if (s > cap) pieces += (s + cap - 1) / cap, cut++;
        else pieces++;
        if (s > most) most = s;
    }
    if (!cut && !clamped) {
        next(cb, d);
        return;
    }
    int owned;
    VkImageMemoryBarrier2 *out = take(cb, (size_t)pieces * sizeof(*out), &owned);
    if (!out) {
        next(cb, d);
        return;
    }
    uint32_t o = 0, merged = 0;
    for (uint32_t i = 0; i < d->imageMemoryBarrierCount; i++) {
        VkImageMemoryBarrier2 b = d->pImageMemoryBarriers[i];
        VkImageSubresourceRange asked = b.subresourceRange;
        if (clamp_range(id, b.image, &b.subresourceRange)) {
            diag_image(id, b.image, b.oldLayout, b.newLayout, &asked, asked.layerCount);
            /* several slice ranges of one 3D image become the same whole-image range: one barrier, the masks of all (overlapping
             * transitions in one call are not allowed) */
            uint32_t k;
            for (k = 0; k < o && !same_sub(&out[k], &b); k++) {}
            if (k < o) {
                out[k].srcStageMask |= b.srcStageMask, out[k].srcAccessMask |= b.srcAccessMask;
                out[k].dstStageMask |= b.dstStageMask, out[k].dstAccessMask |= b.dstAccessMask;
                merged++;
                continue;
            }
        }
        uint32_t c = 0, s = slots_of(id, b.oldLayout, b.newLayout, b.srcQueueFamilyIndex, b.dstQueueFamilyIndex, b.image, &b.subresourceRange,
                                     cap, &c);
        if (s <= cap) {
            out[o++] = b;
            continue;
        }
        diag_image(id, b.image, b.oldLayout, b.newLayout, &b.subresourceRange, c);
        for (uint32_t base = b.subresourceRange.baseArrayLayer, left = c; left;) {
            uint32_t k = left < cap ? left : cap;
            out[o] = b;
            out[o].subresourceRange.baseArrayLayer = base;
            out[o].subresourceRange.layerCount = k;
            o++, base += k, left -= k;
        }
    }
    VkDependencyInfo di = *d;
    di.imageMemoryBarrierCount = o;
    di.pImageMemoryBarriers = out;
    next(cb, &di);
    if (cut && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        VKB_INFO("barrier_layers: device %u: a vkCmdPipelineBarrier2 image barrier changing %llu array layers cut into ranges of at most %u "
                 "in the same call (Arm's driver overflows its stack past 16 per barrier; VKBRIDGE_BARRIER_LAYERS=0 sends it whole)", id,
                 (unsigned long long)most, cap);
    if (clamped && __atomic_add_fetch(&n_clamped[id], clamped, __ATOMIC_RELAXED) == clamped)
        VKB_INFO("barrier_layers: device %u: a vkCmdPipelineBarrier2 image barrier naming layers past its image's own (a 3D image's slices as "
                 "layers) clamped to the image's layers (Arm's driver reads per-layer records past their end)", id);
    __atomic_add_fetch(&n_merged[id], merged, __ATOMIC_RELAXED);
    __atomic_add_fetch(&n_cut_b2[id], cut, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&n_max_slots[id], __ATOMIC_RELAXED);
    while (most > m && !__atomic_compare_exchange_n(&n_max_slots[id], &m, most, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (owned) free(out);
}

static VKAPI_ATTR void VKAPI_CALL ls_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags f,
                                                        uint32_t nm, const VkMemoryBarrier *pm, uint32_t nb, const VkBufferMemoryBarrier *pb,
                                                        uint32_t ni, const VkImageMemoryBarrier *pi)
{
    uint32_t id = tid();
    PFN_vkCmdPipelineBarrier next = fix_b1_next[id];
    uint32_t cap = cap_of[id];
    if (!ni || !pi) {
        next(cb, ss, ds, f, nm, pm, nb, pb, ni, pi);
        return;
    }
    VkImageMemoryBarrier *cl = NULL;
    int cl_owned = 0;
    for (uint32_t i = 0; i < ni; i++) {
        VkImageSubresourceRange r = pi[i].subresourceRange;
        if (!clamp_range(id, pi[i].image, &r)) continue;
        if (!cl) {
            cl = take(cb, (size_t)ni * sizeof(*cl), &cl_owned);
            if (!cl) break;
            memcpy(cl, pi, (size_t)ni * sizeof(*cl));
        }
        diag_image(id, pi[i].image, pi[i].oldLayout, pi[i].newLayout, &pi[i].subresourceRange, pi[i].subresourceRange.layerCount);
        cl[i].subresourceRange = r;
        __atomic_add_fetch(&n_clamped[id], 1, __ATOMIC_RELAXED);
    }
    if (cl) { /* merge the barriers the clamp made the same (no overlapping transitions in one call) */
        uint32_t o = 0;
        for (uint32_t i = 0; i < ni; i++) {
            uint32_t k;
            for (k = 0; k < o && !(cl[k].image == cl[i].image && !memcmp(&cl[k].subresourceRange, &cl[i].subresourceRange, sizeof(cl[i].subresourceRange)));
                 k++) {}
            if (k < o) {
                cl[k].srcAccessMask |= cl[i].srcAccessMask, cl[k].dstAccessMask |= cl[i].dstAccessMask;
                __atomic_add_fetch(&n_merged[id], 1, __ATOMIC_RELAXED);
            } else
                cl[o++] = cl[i];
        }
        ni = o, pi = cl;
    }
    uint64_t total = 0, pieces = 0;
    for (uint32_t i = 0; i < ni; i++) {
        uint32_t c = 0, s = slots_of(id, pi[i].oldLayout, pi[i].newLayout, pi[i].srcQueueFamilyIndex, pi[i].dstQueueFamilyIndex, pi[i].image,
                                     &pi[i].subresourceRange, cap, &c);
        total += s;
        pieces += s ? c / cap + 2 : 1;
    }
    if (total <= cap) {
        next(cb, ss, ds, f, nm, pm, nb, pb, ni, pi);
        if (cl_owned) free(cl);
        return;
    }
    size_t ncall_max = (size_t)(total / cap) + ni + 2;
    int owned;
    VkImageMemoryBarrier *out = take(cb, (size_t)pieces * sizeof(*out), &owned);
    uint32_t *brk = malloc(ncall_max * sizeof(*brk));
    if (!out || !brk) {
        if (owned) free(out);
        free(brk);
        next(cb, ss, ds, f, nm, pm, nb, pb, ni, pi);
        if (cl_owned) free(cl);
        return;
    }
    uint32_t ncalls;
    CUT_BODY(VkImageMemoryBarrier, pi, ni, out, brk, ncalls, cap, id);
    uint32_t from = 0;
    for (uint32_t k = 0; k < ncalls; k++) {
        uint32_t n = brk[k] - from;
        if (k == 0) next(cb, ss, ds, f, nm, pm, nb, pb, n, n ? out + from : NULL);
        else if (n) next(cb, ss, ds, f, 0, NULL, 0, NULL, n, out + from);
        from = brk[k];
    }
    say_first(id, "vkCmdPipelineBarrier", (uint32_t)total, ncalls, cap);
    note(id, total, ncalls);
    if (owned) free(out);
    free(brk);
    if (cl_owned) free(cl);
}

static VKAPI_ATTR void VKAPI_CALL ls_CmdWaitEvents2(VkCommandBuffer cb, uint32_t n, const VkEvent *ev, const VkDependencyInfo *d)
{
    uint32_t id = tid();
    uint64_t total = 0;
    for (uint32_t e = 0; d && e < n; e++)
        for (uint32_t i = 0; d[e].pImageMemoryBarriers && i < d[e].imageMemoryBarrierCount; i++) {
            const VkImageMemoryBarrier2 *b = &d[e].pImageMemoryBarriers[i];
            total += slots_of(id, b->oldLayout, b->newLayout, b->srcQueueFamilyIndex, b->dstQueueFamilyIndex, b->image, &b->subresourceRange,
                              cap_of[id], NULL);
        }
    if (total > cap_of[id] && __atomic_add_fetch(&n_we2_over[id], 1, __ATOMIC_RELAXED) == 1)
        VKB_WARN("barrier_layers: device %u: a vkCmdWaitEvents2 changing %llu array layers left whole (its dependency info must match its "
                 "vkCmdSetEvent2's; Arm's driver may overflow its stack on it)", id, (unsigned long long)total);
    fix_we2_next[id](cb, n, ev, d);
}

/* ---- the imitation (host): the driver's slots per call, over the cap = the canary ---- */

/* Arm's fill reads the per-layer records of every layer in the range: past the image's own it reads garbage (imitated: the abort) */
static void imi_range(uint32_t id, VkImage h, const VkImageSubresourceRange *r, const char *fn)
{
    VkImageSubresourceRange c = *r;
    if (clamp_range(id, h, &c)) {
        VKB_ERR("test: layer_slots: device %u: a %s names layers %u+%u of an image of %u: per-layer records read past their end (imitated)", id,
                fn, r->baseArrayLayer, r->layerCount, image_layers(id, h));
        abort();
    }
}

static void imi_count(uint32_t id, uint64_t s, const char *fn)
{
    __atomic_add_fetch(&imi_calls[id], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&imi_slots[id], s, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&imi_most[id], __ATOMIC_RELAXED);
    while (s > m && !__atomic_compare_exchange_n(&imi_most[id], &m, s, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (s > imi_cap[id]) {
        VKB_ERR("test: layer_slots: device %u: a %s needs %llu layer slots, over %u: stack corruption detected (imitated)", id, fn,
                (unsigned long long)s, imi_cap[id]);
        abort();
    }
}

static VKAPI_ATTR void VKAPI_CALL im_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    uint32_t id = tid();
    uint64_t sum = 0, most = 0;
    for (uint32_t i = 0; d && d->pImageMemoryBarriers && i < d->imageMemoryBarrierCount; i++) {
        const VkImageMemoryBarrier2 *b = &d->pImageMemoryBarriers[i];
        imi_range(id, b->image, &b->subresourceRange, "vkCmdPipelineBarrier2");
        uint64_t s = slots_of(id, b->oldLayout, b->newLayout, b->srcQueueFamilyIndex, b->dstQueueFamilyIndex, b->image, &b->subresourceRange,
                              imi_cap[id], NULL);
        sum += s;
        if (s > most) most = s;
    }
    /* Arm's vkCmdPipelineBarrier2 fills 16 slots per image barrier (0x8a040c -> 0x8aa470): the largest barrier counts */
    __atomic_add_fetch(&imi_slots[id], sum, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&imi_slots[id], most, __ATOMIC_RELAXED);
    imi_count(id, most, "vkCmdPipelineBarrier2 image barrier");
    imi_b2_next[id](cb, d);
}

static VKAPI_ATTR void VKAPI_CALL im_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags f,
                                                        uint32_t nm, const VkMemoryBarrier *pm, uint32_t nb, const VkBufferMemoryBarrier *pb,
                                                        uint32_t ni, const VkImageMemoryBarrier *pi)
{
    uint32_t id = tid();
    uint64_t s = 0;
    for (uint32_t i = 0; pi && i < ni; i++) imi_range(id, pi[i].image, &pi[i].subresourceRange, "vkCmdPipelineBarrier");
    for (uint32_t i = 0; pi && i < ni; i++)
        s += slots_of(id, pi[i].oldLayout, pi[i].newLayout, pi[i].srcQueueFamilyIndex, pi[i].dstQueueFamilyIndex, pi[i].image,
                      &pi[i].subresourceRange, imi_cap[id], NULL);
    imi_count(id, s, "vkCmdPipelineBarrier");
    imi_b1_next[id](cb, ss, ds, f, nm, pm, nb, pb, ni, pi);
}

static int want_images(vkb_srv_table *t)
{
    return t->dt.vkCreateImage && t->dt.vkDestroyImage;
}

static void hook_images(vkb_srv_table *t)
{
    if (ci_next[t->id]) return;
    if (!tab_of(t->id)) { /* one device per id at a time: its hook runs before any of its calls */
        ls_tab *T = calloc(1, sizeof(*T));
        if (!T) return; /* without it the device keeps the driver's own create/destroy (no cut by image) */
        pthread_mutex_init(&T->lock, NULL);
        __atomic_store_n(&imgs[t->id], T, __ATOMIC_RELEASE);
    }
    ci_next[t->id] = t->dt.vkCreateImage;
    di_next[t->id] = t->dt.vkDestroyImage;
    t->dt.vkCreateImage = t->real.vkCreateImage = ls_CreateImage;
    t->dt.vkDestroyImage = t->real.vkDestroyImage = ls_DestroyImage;
}

void vkb_layersplit_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !want_images(t)) return;
    uint32_t id = t->id;
    n_clamped[id] = n_merged[id] = n_cut_b2[id] = n_split[id] = n_calls_out[id] = n_max_slots[id] = n_we2_over[id] = 0;
    const char *im = getenv("VKBRIDGE_TEST_LAYER_SLOTS");
    if (im && *im && atoi(im) > 0) {
        hook_images(t);
        imi_cap[id] = (uint32_t)atoi(im);
        imi_calls[id] = imi_slots[id] = imi_most[id] = 0;
        if (t->dt.vkCmdPipelineBarrier2) {
            imi_b2_next[id] = t->dt.vkCmdPipelineBarrier2;
            t->dt.vkCmdPipelineBarrier2 = t->real.vkCmdPipelineBarrier2 = im_CmdPipelineBarrier2;
        }
        if (t->dt.vkCmdPipelineBarrier) {
            imi_b1_next[id] = t->dt.vkCmdPipelineBarrier;
            t->dt.vkCmdPipelineBarrier = t->real.vkCmdPipelineBarrier = im_CmdPipelineBarrier;
        }
        VKB_WARN("VKBRIDGE_TEST_LAYER_SLOTS: device %u: a barrier call changing more than %u array layers aborts the server (imitated)", id,
                 imi_cap[id]);
    }
    const char *v = vkb_srv_env("VKBRIDGE_BARRIER_LAYERS");
    uint32_t cap = DEFAULT_MAX;
    int on;
    if (v && *v) {
        int n = atoi(v);
        on = strcmp(v, "0") != 0;
        if (n >= 2 && n <= 256) cap = (uint32_t)n;
    } else {
        VkPhysicalDeviceProperties pp;
        memset(&pp, 0, sizeof(pp));
        if (t->real.vkGetPhysicalDeviceProperties) t->real.vkGetPhysicalDeviceProperties(t->physical, &pp);
        on = vkb_driver_id(&t->real, t->physical, t->api_version) == VK_DRIVER_ID_ARM_PROPRIETARY && pp.vendorID == 0x13B5u;
    }
    if (!on) {
        if (v && *v) VKB_INFO("barrier_layers off on device %u (VKBRIDGE_BARRIER_LAYERS=0)", id);
        return;
    }
    hook_images(t);
    cap_of[id] = cap;
    if (t->dt.vkCmdPipelineBarrier2) {
        fix_b2_next[id] = t->dt.vkCmdPipelineBarrier2;
        t->dt.vkCmdPipelineBarrier2 = t->real.vkCmdPipelineBarrier2 = ls_CmdPipelineBarrier2;
    }
    if (t->dt.vkCmdPipelineBarrier) {
        fix_b1_next[id] = t->dt.vkCmdPipelineBarrier;
        t->dt.vkCmdPipelineBarrier = t->real.vkCmdPipelineBarrier = ls_CmdPipelineBarrier;
    }
    if (t->dt.vkCmdWaitEvents2) {
        fix_we2_next[id] = t->dt.vkCmdWaitEvents2;
        t->dt.vkCmdWaitEvents2 = t->real.vkCmdWaitEvents2 = ls_CmdWaitEvents2;
    }
    if (v && *v) VKB_INFO("barrier_layers on on device %u (VKBRIDGE_BARRIER_LAYERS=%s: at most %u layers per barrier call)", id, v, cap);
}

void vkb_layersplit_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    uint32_t id = t->id;
    if (fix_b2_next[id] || fix_b1_next[id]) {
        uint64_t s = __atomic_load_n(&n_split[id], __ATOMIC_RELAXED);
        uint64_t c2 = __atomic_load_n(&n_cut_b2[id], __ATOMIC_RELAXED);
        if (n_clamped[id])
            VKB_INFO("barrier_layers: device %u: %llu image barrier(s) past their image's layers clamped (%llu merged "
                     "into another of the same call)", id, (unsigned long long)n_clamped[id], (unsigned long long)n_merged[id]);
        if (s || c2 || n_we2_over[id])
            VKB_INFO("barrier_layers: device %u: %llu vkCmdPipelineBarrier2 image barrier(s) cut in place; %llu vkCmdPipelineBarrier call(s) "
                     "split into %llu; most layers in one: %llu; %llu vkCmdWaitEvents2 over the cap left whole", id, (unsigned long long)c2,
                     (unsigned long long)s, (unsigned long long)n_calls_out[id], (unsigned long long)n_max_slots[id],
                     (unsigned long long)n_we2_over[id]);
        fix_b2_next[id] = NULL;
        fix_b1_next[id] = NULL;
        fix_we2_next[id] = NULL;
    }
    if (imi_b2_next[id] || imi_b1_next[id]) {
        VKB_INFO("test: layer_slots: device %u: %llu call(s), %llu slot(s), most in one call %llu", id, (unsigned long long)imi_calls[id],
                 (unsigned long long)imi_slots[id], (unsigned long long)imi_most[id]);
        imi_b2_next[id] = NULL;
        imi_b1_next[id] = NULL;
    }
    ls_tab *T = tab_of(id);
    if (ci_next[id] && T) {
        pthread_mutex_lock(&T->lock);
        for (unsigned b = 0; b < IMG_BUCKETS; b++)
            for (img_rec *r = T->b[b], *nx; r; r = nx) nx = r->next, free(r);
        memset(T->b, 0, sizeof(T->b));
        pthread_mutex_unlock(&T->lock);
        ci_next[id] = NULL;
        di_next[id] = NULL;
    }
}
