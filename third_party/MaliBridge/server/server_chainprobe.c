/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * RE Village flicker chain probe and descriptor tracking.
 *
 * Why: RE Village's title/spawn flicker on the Mali-G925 is one compute pipeline dispatched again and again with a new 8-byte push block
 * each time and no barrier between (arm B mode 5/6, server_conn.c). Mode 6 puts a light barrier before every such repeat (~23k/s, -11.9 %
 * fps); a split of the hashes (bis.out R1) showed two pipelines carry the flicker. The first chain probe (94a37352) sampled one
 * chain every 3 s a device and always caught the first chain of the command buffer (the same pipeline), and the push words alone
 * cannot say whether dispatch k+1 reads what k wrote: vkd3d-proton passes descriptor-table offsets (heap indices) there, two fresh slots a
 * dispatch. This file resolves those indices.
 *
 * Off unless VKBRIDGE_CHAIN_PROBE=1 (the per-hash chain lines), VKBRIDGE_DESC_TRACK=1 or VKBRIDGE_DISPATCH_BARRIER=7 (arm W-E: a
 * barrier only where a hazard is seen) names it when the device is made (VKBRIDGE_DISPATCH_BARRIER_PROC filters, as for arm B). Then,
 * beneath the set names (server_dsmap.c), so every handle is the driver's:
 *   - vkUpdateDescriptorSets writes and copies are kept per (set, binding, element): the descriptor type and the view or buffer range
 *     (a cache of 2^17 entries; a full probe window evicts the oldest write; a copy from an element not seen clears the target);
 *   - vkCreateImageView / vkCreateBufferView: each view's image + mip/layer range or buffer + byte range;
 *   - during a replay (this thread's recording): the compute sets bound, the compute push words, each dispatch's group counts.
 * At each dispatch of a chain (one compute pipeline, nothing but pushes between) the server's replay asks vkb_cprobe_pre(): each push
 * word is taken as a heap index and looked up in every array of the bound sets (vkd3d-proton keeps one set per descriptor type over
 * one D3D12 heap, so a heap slot exists in each; the newest write is the live one). Storage descriptors count as written, all as read.
 * The resolved resources are checked against those of the chain's dispatches since the last barrier: read-after-write, write-after-read
 * or write-after-write on the same image (overlapping mips and layers) or buffer (overlapping bytes) = a hazard. Nothing resolved, or
 * more than 32 resources since the barrier = unknown (arm W-E then adds the barrier).
 * VKBRIDGE_CHAIN_PROBE=1: for each distinct compute hash (at most 64 a device; VKBRIDGE_CHAIN_PROBE_HASHES=h-/k- list narrows it) the
 * first VKBRIDGE_CHAIN_PROBE_N chains (default 1) that reach their 2nd dispatch are logged dispatch by dispatch (at most 24): groups,
 * push words, what each word resolves to, the verdict; and a line at the chain's end (edges with a hazard / clean / unknown, distinct
 * images and buffers). The modules in VKBRIDGE_CHAIN_PROBE_SPV (h-/k- list; default RE8's four G925 chain hashes c265/bb9c/6d31/7b34) are
 * appended once each to <cache dir>/chainprobe-spirv.bin (magic 'VKBCPSV1', then per module: u64 h, u64 k, u32 bytes, u32 0, code),
 * never past VKBRIDGE_CHAIN_PROBE_SPV_MAX bytes (default 4 MiB) for the file: one file, safe to delete, no folder for the report to scan.
 * Cost when on: a mutex per descriptor write/copy, a few cache lookups per chained dispatch (~12 for RE8's 2-word pushes), 8.4 MiB of
 * tables; off: nothing installed, the replay's per-dispatch check is one flag.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "spirv_access.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define DBITS 17 /* descriptor entries */
#define VBITS 18 /* views (fcap: RE4 makes more than 2^16) */
#define PROBE 8
#define ARRAYS 64
#define HEAPS 64      /* sets made with a variable descriptor count (vkd3d-proton's heaps): kept dense, never evicted */
#define DARRS 128     /* dense arrays (heap set, binding) */
#define PAGE_BITS 12  /* 4096 elements a page, allocated at its first write */
#define PAGES 512     /* elements below 2^21 (fcap: vkd3d mb_heap_clamp heaps are 2^20 + 1) */
#define REFL 8192     /* modules' declared (set, binding) pairs */
#define REFL_PAIRS 12
#define PC_WORDS 16
#define WORDS 8    /* push words taken as heap indices */
#define RES 16     /* resources resolved for one dispatch */
#define ACC 64     /* a chain's resources since the last barrier */
#define SAMPLED 64 /* distinct hashes a device samples */
#define LOG_MAX 24

typedef struct {
    uint64_t set;
    uint32_t binding, elem;
    uint64_t seq;
    uint32_t type, absent;
    uint64_t obj, off, range; /* view (image / texel buffer) or buffer + range */
} dent;

typedef struct {
    uint64_t view, seq;
    uint8_t buf; /* 1: a buffer view */
    uint64_t obj;
    uint64_t a0, a1; /* mips [a0, a1) or bytes */
    uint32_t l0, l1; /* layers */
    uint32_t fmt;
} vent;

typedef struct {
    uint8_t kind; /* 1 image, 2 buffer, 3 a view not seen */
    uint8_t w, r; /* the module writes / reads it (its SPIR-V when known, else: storage = both, the rest = read) */
    uint64_t obj, a0, a1;
    uint32_t l0, l1;
} res;

typedef struct {
    uint32_t word, val;
    uint32_t type, set_idx, binding;
    uint32_t used; /* the module's access through it (1 read, 2 write; 0: not known) */
    uint32_t other; /* unresolved: entries at that index in arrays not bound / not declared by the module */
    int ri; /* index into r, -1 none */
} wres;

typedef struct {
    uint32_t gx, gy, gz;
    int indirect;
    uint32_t npc, pc[WORDS];
    uint32_t nw;
    wres w[WORDS];
    uint32_t nr;
    res r[RES];
    int verdict; /* 1 hazard, 0 none, -1 unknown */
    int rverdict; /* the same without write-after-write (mode 13/14): 1 RAW/WAR, 0 none, -1 unknown */
    char what[12];
} drec;

static pthread_mutex_t dlk = PTHREAD_MUTEX_INITIALIZER;
static dent *dtab;
static vent *vtab;
static uint64_t dseq, vseq;
static struct {
    uint64_t set;
    uint32_t binding;
} arr[ARRAYS];
static uint32_t narr;
static uint64_t n_writes, n_copies, n_copy_unknown, n_tmpl, n_evict, n_views, n_beyond, n_pages;
/* v2 (11-22, after the G925 tablet's run 1: RE8's bb9c words and one c265 chain resolved nothing): heap sets are dense (no eviction of the
 * descriptors written at load); each module's declared (set, binding) pairs narrow the lookup (run 1's c265 'WAW' was a set 1 binding 2
 * storage buffer the module never declares) */
static uint64_t heaps[HEAPS];
static uint32_t nheaps;
typedef struct {
    uint64_t set;
    uint32_t binding;
    dent *page[PAGES];
} darr;
static darr *darrs[DARRS];
static uint32_t ndarr;
typedef struct {
    uint64_t h;
    uint32_t n;
    uint32_t pair[REFL_PAIRS]; /* set << 16 | binding */
    uint8_t acc[REFL_PAIRS];   /* 1 read, 2 written (loads/fetches/reads vs stores/writes/atomics through it) */
} refl;
static refl *rtab;
static int track_global;
static int spv_global;

typedef struct {
    int on, log, nmax;
    int tracking; /* descriptor tracking running (mode 15: until the learning ends) */
    /* mode 15 (learn, then stop): per compute hash seen in repeat chains, chains and edges; the learned set's file */
    int m15, learned;
    pthread_mutex_t llk;
    uint32_t nl, learn_chains;
    struct {
        uint64_t h;
        uint32_t chains, haz, clean, unk;
        uint8_t state; /* 0 learning, 1 hazard (barrier), 2 independent (none), 3 pending (barrier; learn again next start) */
        uint8_t from_file; /* pending in the file: the learning waits for it (up to VKBRIDGE_LEARN_MAX_S) */
    } L[256];
    uint64_t t0_ns, learn_ns, max_ns, last_new_ns, unlearned;
    char path[640];
    PFN_vkUpdateDescriptorSets upd;
    PFN_vkAllocateDescriptorSets alloc;
    PFN_vkBindBufferMemory bbm;
    PFN_vkCreateBuffer cb;
    PFN_vkBindBufferMemory2 bbm2;
    uint64_t stat_ns;
    PFN_vkUpdateDescriptorSetWithTemplate tmpl;
    PFN_vkCreateImageView civ;
    PFN_vkCreateBufferView cbv;
    PFN_vkCmdBindDescriptorSets bds;
    PFN_vkCmdBindDescriptorSets2 bds2;
    PFN_vkCmdPushConstants pc;
    PFN_vkCmdDispatch disp;
    PFN_vkCmdDispatchBase dispb;
    PFN_vkCmdDispatchIndirect dispi;
    pthread_mutex_t slk;
    uint32_t nsampled;
    struct {
        uint64_t h;
        uint32_t n;
    } sampled[SAMPLED];
    uint64_t list[64];
    uint8_t list_key[64];
    uint32_t nlist;
    uint64_t chains_logged;
} cp_dev;
static cp_dev *cdevs[VKB_MAX_TABLES];

static __thread struct {
    VkCommandBuffer cb;
    uint64_t sets[8];
    uint32_t pc[PC_WORDS];
    uint16_t pcv;
    uint32_t gx, gy, gz;
    int indirect;
    drec cur, prev;
    int have_prev;
    res acc[ACC];
    uint32_t nacc;
    int acc_over;
    int log_left;
    uint64_t log_h, log_k;
    int log_dev;
    unsigned e_haz, e_clean, e_unk, e_raw, e_war, e_waw;
    uint64_t dist[32];
    uint32_t ndist, nimg, nbuf;
} tl;

static unsigned dmix(uint64_t set, uint32_t b, uint32_t e, unsigned bits)
{
    uint64_t k = set ^ ((uint64_t)b << 40) ^ ((uint64_t)e * 0x9e3779b97f4a7c15ull);
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (unsigned)(k & ((1u << bits) - 1));
}

/* heap sets: append-only (readers take no lock); a thread's last answer is kept */
static __thread uint64_t th_set;
static __thread int th_is;
static int is_heap(uint64_t set)
{
    if (set == th_set && set) return th_is;
    uint32_t n = __atomic_load_n(&nheaps, __ATOMIC_ACQUIRE);
    int r = 0;
    for (uint32_t i = 0; i < n && !r; i++) r = __atomic_load_n(&heaps[i], __ATOMIC_RELAXED) == set;
    th_set = set, th_is = r;
    return r;
}

/* the dense slot of a heap set's element, NULL when not there (make 0) or out of range. Lock-free but for making an array or a page
 * (dlk): arrays are append-only (DARRS at most, later ones not kept), pages are published with a release store */
static __thread struct {
    uint64_t set;
    uint32_t b;
    darr *a;
} tc[4];
static __thread unsigned tcn;
static dent *dslot(uint64_t set, uint32_t b, uint32_t e, int make)
{
    if (e >= (uint32_t)PAGES << PAGE_BITS) {
        if (make) __atomic_add_fetch(&n_beyond, 1, __ATOMIC_RELAXED);
        return NULL;
    }
    darr *a = NULL;
    for (unsigned i = 0; i < 4 && !a; i++)
        if (tc[i].a && tc[i].set == set && tc[i].b == b) a = tc[i].a;
    if (!a) {
        uint32_t n = __atomic_load_n(&ndarr, __ATOMIC_ACQUIRE);
        for (uint32_t i = 0; i < n && !a; i++) {
            darr *x = __atomic_load_n(&darrs[i], __ATOMIC_ACQUIRE);
            if (x && x->set == set && x->binding == b) a = x;
        }
        if (!a && make) {
            pthread_mutex_lock(&dlk);
            n = ndarr;
            for (uint32_t i = 0; i < n && !a; i++)
                if (darrs[i]->set == set && darrs[i]->binding == b) a = darrs[i];
            if (!a && n < DARRS && (a = calloc(1, sizeof(*a)))) {
                a->set = set, a->binding = b;
                __atomic_store_n(&darrs[n], a, __ATOMIC_RELEASE);
                __atomic_store_n(&ndarr, n + 1, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&dlk);
        }
        if (!a) return NULL;
        tc[tcn & 3].set = set, tc[tcn & 3].b = b, tc[tcn & 3].a = a, tcn++;
    }
    dent *pg = __atomic_load_n(&a->page[e >> PAGE_BITS], __ATOMIC_ACQUIRE);
    if (!pg) {
        if (!make) return NULL;
        pthread_mutex_lock(&dlk);
        pg = a->page[e >> PAGE_BITS];
        if (!pg && (pg = calloc((size_t)1 << PAGE_BITS, sizeof(dent)))) {
            __atomic_store_n(&a->page[e >> PAGE_BITS], pg, __ATOMIC_RELEASE);
            n_pages++;
        }
        pthread_mutex_unlock(&dlk);
        if (!pg) return NULL;
    }
    dent *d = &pg[e & ((1u << PAGE_BITS) - 1)];
    if (!make && !__atomic_load_n(&d->seq, __ATOMIC_ACQUIRE)) return NULL;
    if (make) d->set = set, d->binding = b, d->elem = e;
    return d;
}

/* non-heap sets: the evicting cache, dlk held by the caller */
static dent *dfind(uint64_t set, uint32_t b, uint32_t e, int make)
{
    if (is_heap(set)) return dslot(set, b, e, make);
    unsigned mask = (1u << DBITS) - 1, i = dmix(set, b, e, DBITS);
    dent *old = NULL;
    for (unsigned j = 0; j < PROBE; j++) {
        dent *d = &dtab[(i + j) & mask];
        if (d->set == set && d->binding == b && d->elem == e && d->seq) return d;
        if (!make) continue;
        if (!d->seq) return d->set = set, d->binding = b, d->elem = e, d;
        if (!old || d->seq < old->seq) old = d;
    }
    if (!make) return NULL;
    n_evict++;
    old->set = set, old->binding = b, old->elem = e;
    return old;
}

static __thread uint64_t an_set;
static __thread uint32_t an_b = UINT32_MAX;
static void arr_note_locked(uint64_t set, uint32_t b);
static void arr_note(uint64_t set, uint32_t b)
{
    if (set == an_set && b == an_b) return;
    an_set = set, an_b = b;
    pthread_mutex_lock(&dlk);
    arr_note_locked(set, b);
    pthread_mutex_unlock(&dlk);
}
static void arr_note_locked(uint64_t set, uint32_t b)
{
    for (uint32_t i = 0; i < narr; i++)
        if (arr[i].set == set && arr[i].binding == b) return;
    if (narr < ARRAYS) {
        arr[narr].set = set, arr[narr].binding = b;
        __atomic_store_n(&narr, narr + 1, __ATOMIC_RELEASE);
    }
}

/* dlk held */
static vent *vfind(uint64_t view, int make)
{
    unsigned mask = (1u << VBITS) - 1, i = dmix(view, 7, 0, VBITS);
    vent *old = NULL;
    for (unsigned j = 0; j < PROBE; j++) {
        vent *v = &vtab[(i + j) & mask];
        if (v->view == view && v->seq) return v;
        if (!make) continue;
        if (!v->seq) return v->view = view, v;
        if (!old || v->seq < old->seq) old = v;
    }
    if (!make) return NULL;
    old->view = view;
    return old;
}

static cp_dev *cur_dev(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < VKB_MAX_TABLES ? cdevs[t->id] : NULL;
}

static cp_dev *any_dev(void)
{
    cp_dev *x = cur_dev();
    for (uint32_t i = 0; !x && i < VKB_MAX_TABLES; i++) x = cdevs[i];
    return x;
}

/* a device-level call: the device's own record (its next pointers), the calling request's first */
static cp_dev *dev_of(VkDevice d)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->id < VKB_MAX_TABLES && cdevs[t->id] && t->device == d) return cdevs[t->id];
    for (uint32_t i = 0; i < VKB_MAX_TABLES; i++) {
        vkb_srv_table *u = cdevs[i] ? vkb_table_get(i) : NULL;
        if (u && u->device == d) return cdevs[i];
    }
    return any_dev();
}

/* one descriptor element: heap sets lock-free (the entry's fields, then its seq with a release store), the rest under dlk */
static void put(uint64_t set, uint32_t b, uint32_t e, uint32_t type, uint64_t obj, uint64_t off, uint64_t range, int absent)
{
    int heap = is_heap(set);
    if (!heap) pthread_mutex_lock(&dlk);
    dent *d = dfind(set, b, e, 1);
    if (d) {
        d->type = type, d->obj = obj, d->off = off, d->range = range, d->absent = absent;
        __atomic_store_n(&d->seq, __atomic_add_fetch(&dseq, 1, __ATOMIC_RELAXED), __ATOMIC_RELEASE);
    }
    if (!heap) pthread_mutex_unlock(&dlk);
}

static int get(uint64_t set, uint32_t b, uint32_t e, dent *out)
{
    int heap = is_heap(set), ok = 0;
    if (!heap) pthread_mutex_lock(&dlk);
    const dent *d = dfind(set, b, e, 0);
    if (d) *out = *d, ok = 1;
    if (!heap) pthread_mutex_unlock(&dlk);
    return ok;
}

static VKAPI_ATTR void VKAPI_CALL cp_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                          const VkCopyDescriptorSet *cp)
{
    cp_dev *x = dev_of(d);
    if (!x || !x->upd) return;
    if (__atomic_load_n(&x->tracking, __ATOMIC_RELAXED)) {
        uint64_t nwr = 0, ncp = 0, nun = 0;
        for (uint32_t i = 0; i < nw; i++) {
            const VkWriteDescriptorSet *q = &w[i];
            uint32_t t = (uint32_t)q->descriptorType;
            for (uint32_t k = 0; k < q->descriptorCount && k < 4096; k++) {
                uint64_t obj = 0, off = 0, range = 0;
                if (t <= 3 || t == 10) obj = q->pImageInfo ? (uint64_t)(uintptr_t)q->pImageInfo[k].imageView : 0;
                else if (t == 4 || t == 5) obj = q->pTexelBufferView ? (uint64_t)(uintptr_t)q->pTexelBufferView[k] : 0;
                else if (t >= 6 && t <= 9 && q->pBufferInfo)
                    obj = (uint64_t)(uintptr_t)q->pBufferInfo[k].buffer, off = q->pBufferInfo[k].offset, range = q->pBufferInfo[k].range;
                else continue;
                put((uint64_t)(uintptr_t)q->dstSet, q->dstBinding, q->dstArrayElement + k, t, obj, off, range, !obj);
                nwr++;
            }
            if (q->descriptorCount) arr_note((uint64_t)(uintptr_t)q->dstSet, q->dstBinding);
        }
        for (uint32_t i = 0; i < nc; i++) {
            const VkCopyDescriptorSet *q = &cp[i];
            for (uint32_t k = 0; k < q->descriptorCount && k < 4096; k++) {
                dent src;
                int ok = get((uint64_t)(uintptr_t)q->srcSet, q->srcBinding, q->srcArrayElement + k, &src);
                if (ok && !src.absent)
                    put((uint64_t)(uintptr_t)q->dstSet, q->dstBinding, q->dstArrayElement + k, src.type, src.obj, src.off, src.range, 0);
                else
                    put((uint64_t)(uintptr_t)q->dstSet, q->dstBinding, q->dstArrayElement + k, 0, 0, 0, 0, 1), nun += !ok;
                ncp++;
            }
            if (q->descriptorCount) arr_note((uint64_t)(uintptr_t)q->dstSet, q->dstBinding);
        }
        __atomic_add_fetch(&n_writes, nwr, __ATOMIC_RELAXED), __atomic_add_fetch(&n_copies, ncp, __ATOMIC_RELAXED);
        if (nun) __atomic_add_fetch(&n_copy_unknown, nun, __ATOMIC_RELAXED);
    }
    x->upd(d, nw, w, nc, cp);
}

static VKAPI_ATTR VkResult VKAPI_CALL cp_AllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *out)
{
    cp_dev *x = dev_of(d);
    if (!x || !x->alloc) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->alloc(d, ai, out);
    if (r != VK_SUCCESS || !ai || !out) return r;
    int variable = 0;
    for (const VkBaseInStructure *p = ai->pNext; p; p = p->pNext)
        variable |= p->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO;
    if (!variable) return r;
    pthread_mutex_lock(&dlk);
    for (uint32_t i = 0; i < ai->descriptorSetCount && nheaps < HEAPS; i++) {
        __atomic_store_n(&heaps[nheaps], (uint64_t)(uintptr_t)out[i], __ATOMIC_RELAXED);
        __atomic_store_n(&nheaps, nheaps + 1, __ATOMIC_RELEASE); /* later heaps (past HEAPS): the evicting cache */
    }
    pthread_mutex_unlock(&dlk);
    return r;
}

/* a module's declared (set, binding) pairs and what its code does through each (spirv_access.h) */
static void refl_note(uint64_t h, const uint32_t *w, size_t size)
{
    if (!rtab || !h) return;
    refl r;
    memset(&r, 0, sizeof(r));
    r.h = h;
    r.n = vkb_spv_binding_access(w, size, r.pair, r.acc, REFL_PAIRS);
    unsigned slot = dmix(h, 3, 1, 13);
    pthread_mutex_lock(&dlk);
    rtab[slot & (REFL - 1)] = r; /* direct-mapped: a collision forgets the older module (its lookups then go unfiltered) */
    pthread_mutex_unlock(&dlk);
}

/* dlk held: the module's pairs, NULL when not known or none declared */
static const refl *refl_of(uint64_t h)
{
    if (!rtab || !h) return NULL;
    const refl *r = &rtab[dmix(h, 3, 1, 13) & (REFL - 1)];
    return r->h == h && r->n ? r : NULL;
}

static VKAPI_ATTR void VKAPI_CALL cp_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void *data)
{
    cp_dev *x = dev_of(d);
    if (!x || !x->tmpl) return;
    __atomic_add_fetch(&n_tmpl, 1, __ATOMIC_RELAXED); /* not followed: a template's layout is not kept here */
    x->tmpl(d, s, t, data);
}

static VKAPI_ATTR VkResult VKAPI_CALL cp_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    cp_dev *x = dev_of(d);
    if (!x || !x->civ) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->civ(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        pthread_mutex_lock(&dlk);
        vent *v = vfind((uint64_t)(uintptr_t)*out, 1);
        const VkImageSubresourceRange *sr = &ci->subresourceRange;
        v->seq = ++vseq, v->buf = 0, v->obj = (uint64_t)(uintptr_t)ci->image, v->fmt = (uint32_t)ci->format;
        v->a0 = sr->baseMipLevel, v->a1 = sr->levelCount == VK_REMAINING_MIP_LEVELS ? 1u << 16 : (uint64_t)sr->baseMipLevel + sr->levelCount;
        v->l0 = sr->baseArrayLayer, v->l1 = sr->layerCount == VK_REMAINING_ARRAY_LAYERS ? 1u << 30 : sr->baseArrayLayer + sr->layerCount;
        n_views++;
        pthread_mutex_unlock(&dlk);
    }
    return r;
}

/* a buffer's memory and offset: two VkBuffers placed on the same memory (vkd3d-proton's placed resources) compare by memory */
static void buf_bound(VkBuffer b, VkDeviceMemory m, VkDeviceSize off)
{
    if (!b || !m) return;
    pthread_mutex_lock(&dlk);
    vent *v = vfind((uint64_t)(uintptr_t)b ^ 0x8000000000000000ull, 1);
    uint64_t size = v->seq && (v->buf == 2 || v->buf == 3) ? v->a1 : 0; /* the size vkCreateBuffer gave, kept */
    v->seq = ++vseq, v->buf = 2, v->obj = (uint64_t)(uintptr_t)m, v->a0 = off, v->a1 = size;
    pthread_mutex_unlock(&dlk);
}

/* a buffer's size (buf 3 until it is bound): a VK_WHOLE_SIZE view or descriptor ends at the buffer's end, not at infinity (run 4: with
 * the memory translation an open-ended range overlapped every later buffer placed on the same memory: false hazards, 7b34 learned H) */
static VKAPI_ATTR VkResult VKAPI_CALL cp_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *out)
{
    cp_dev *x = dev_of(d);
    if (!x || !x->cb) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->cb(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        pthread_mutex_lock(&dlk);
        vent *v = vfind((uint64_t)(uintptr_t)*out ^ 0x8000000000000000ull, 1);
        v->seq = ++vseq, v->buf = 3, v->obj = 0, v->a0 = 0, v->a1 = ci->size;
        pthread_mutex_unlock(&dlk);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL cp_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize off)
{
    cp_dev *x = dev_of(d);
    if (!x || !x->bbm) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->bbm(d, b, m, off);
    if (r == VK_SUCCESS) buf_bound(b, m, off);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL cp_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *bi)
{
    cp_dev *x = dev_of(d);
    if (!x || !x->bbm2) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->bbm2(d, n, bi);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n && bi; i++) buf_bound(bi[i].buffer, bi[i].memory, bi[i].memoryOffset);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL cp_CreateBufferView(VkDevice d, const VkBufferViewCreateInfo *ci, const VkAllocationCallbacks *a, VkBufferView *out)
{
    cp_dev *x = dev_of(d);
    if (!x || !x->cbv) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->cbv(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        pthread_mutex_lock(&dlk);
        vent *v = vfind((uint64_t)(uintptr_t)*out, 1);
        v->seq = ++vseq, v->buf = 1, v->obj = (uint64_t)(uintptr_t)ci->buffer, v->fmt = (uint32_t)ci->format;
        v->a0 = ci->offset, v->a1 = ci->range == VK_WHOLE_SIZE ? ~0ull : ci->offset + ci->range, v->l0 = 0, v->l1 = 1;
        n_views++;
        pthread_mutex_unlock(&dlk);
    }
    return r;
}

static void bound(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkDescriptorSet *sets)
{
    if (cb != vkb_srv_replay_cb) return;
    if (tl.cb != cb) memset(tl.sets, 0, sizeof(tl.sets)), tl.cb = cb;
    for (uint32_t i = 0; i < n && first + i < 8; i++) tl.sets[first + i] = (uint64_t)(uintptr_t)sets[i];
}

static VKAPI_ATTR void VKAPI_CALL cp_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n,
                                                           const VkDescriptorSet *sets, uint32_t ndo, const uint32_t *dofs)
{
    cp_dev *x = cur_dev();
    if (!x) x = any_dev();
    if (!x || !x->bds) return;
    x->bds(cb, bp, l, first, n, sets, ndo, dofs);
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE && sets) bound(cb, first, n, sets);
}

static VKAPI_ATTR void VKAPI_CALL cp_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info)
{
    cp_dev *x = cur_dev();
    if (!x) x = any_dev();
    if (!x || !x->bds2) return;
    x->bds2(cb, info);
    if (info && (info->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) && info->pDescriptorSets)
        bound(cb, info->firstSet, info->descriptorSetCount, info->pDescriptorSets);
}

static VKAPI_ATTR void VKAPI_CALL cp_CmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size,
                                                      const void *v)
{
    cp_dev *x = cur_dev();
    if (!x) x = any_dev();
    if (!x || !x->pc) return;
    x->pc(cb, l, st, off, size, v);
    if (cb != vkb_srv_replay_cb || !(st & VK_SHADER_STAGE_COMPUTE_BIT) || !v) return;
    for (uint32_t i = off / 4; i < PC_WORDS && i * 4 + 4 <= off + size; i++) {
        memcpy(&tl.pc[i], (const uint8_t *)v + (i * 4 - off), 4);
        tl.pcv |= (uint16_t)(1u << i);
    }
}

static VKAPI_ATTR void VKAPI_CALL cp_CmdDispatch(VkCommandBuffer cb, uint32_t x_, uint32_t y, uint32_t z)
{
    cp_dev *x = cur_dev();
    if (!x) x = any_dev();
    if (!x || !x->disp) return;
    tl.gx = x_, tl.gy = y, tl.gz = z, tl.indirect = 0;
    x->disp(cb, x_, y, z);
}

static VKAPI_ATTR void VKAPI_CALL cp_CmdDispatchBase(VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x_, uint32_t y, uint32_t z)
{
    cp_dev *x = cur_dev();
    if (!x) x = any_dev();
    if (!x || !x->dispb) return;
    tl.gx = x_, tl.gy = y, tl.gz = z, tl.indirect = 0;
    x->dispb(cb, bx, by, bz, x_, y, z);
}

static VKAPI_ATTR void VKAPI_CALL cp_CmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off)
{
    cp_dev *x = cur_dev();
    if (!x) x = any_dev();
    if (!x || !x->dispi) return;
    tl.gx = tl.gy = tl.gz = 0, tl.indirect = 1;
    x->dispi(cb, b, off);
}

static void parse_list(const char *src, uint64_t *h, uint8_t *isk, uint32_t *n)
{
    *n = 0;
    for (const char *p = src; p && *p && *n < 64;) {
        while (*p == ' ' || *p == ',') p++;
        uint8_t k = (p[0] == 'k' || p[0] == 'K') && p[1] == '-';
        if (k || ((p[0] == 'h' || p[0] == 'H') && p[1] == '-')) p += 2;
        uint64_t v = 0;
        int nd = 0;
        for (;; p++, nd++) {
            char c = *p;
            int dg = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (dg < 0) break;
            v = v << 4 | (uint64_t)dg;
        }
        while (*p && *p != ',') p++;
        if (nd && v) isk[*n] = k, h[(*n)++] = v;
    }
}

static int list_has(const uint64_t *l, const uint8_t *isk, uint32_t n, uint64_t h, uint64_t k)
{
    for (uint32_t i = 0; i < n; i++)
        if (isk[i] ? (k && l[i] == k) : (h && l[i] == h)) return 1;
    return 0;
}

/* the SPIR-V file: RE8's four G925 chain hashes unless VKBRIDGE_CHAIN_PROBE_SPV names others */
static pthread_mutex_t spv_lk = PTHREAD_MUTEX_INITIALIZER;
static uint64_t spv_list[64];
static uint8_t spv_isk[64], spv_done[64];
static uint32_t spv_n;
static long spv_max = 4l << 20;

void vkb_cprobe_module(uint64_t h, uint64_t k, const uint32_t *code, size_t size)
{
    if (__atomic_load_n(&track_global, __ATOMIC_ACQUIRE)) refl_note(h, code, size);
    if (!__atomic_load_n(&spv_global, __ATOMIC_ACQUIRE) || !code || !size) return;
    pthread_mutex_lock(&spv_lk);
    for (uint32_t i = 0; i < spv_n; i++) {
        if (spv_done[i] || !(spv_isk[i] ? (k && spv_list[i] == k) : (h && spv_list[i] == h))) continue;
        spv_done[i] = 1;
        const char *dir = vkb_pcache_dir();
        char path[600];
        snprintf(path, sizeof(path), "%s/chainprobe-spirv.bin", dir && *dir ? dir : ".");
        struct stat st;
        long have = stat(path, &st) == 0 ? (long)st.st_size : 0;
        if (have + 32 + (long)size > spv_max) {
            VKB_WARN("chain probe: module h-%016llx (k-%016llx, %zu bytes) not saved: %s would pass %ld bytes (VKBRIDGE_CHAIN_PROBE_SPV_MAX)",
                     (unsigned long long)h, (unsigned long long)k, size, path, spv_max);
            break;
        }
        FILE *f = fopen(path, "ab");
        if (!f) {
            VKB_WARN("chain probe: %s: can not open; module h-%016llx not saved", path, (unsigned long long)h);
            break;
        }
        if (!have) fwrite("VKBCPSV1", 1, 8, f);
        uint32_t sz = (uint32_t)size, z = 0;
        fwrite(&h, 8, 1, f), fwrite(&k, 8, 1, f), fwrite(&sz, 4, 1, f), fwrite(&z, 4, 1, f), fwrite(code, 1, size, f);
        fclose(f);
        VKB_INFO("chain probe: module h-%016llx (k-%016llx) saved, %zu bytes, to %s", (unsigned long long)h, (unsigned long long)k, size, path);
        break;
    }
    pthread_mutex_unlock(&spv_lk);
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* llk held */
static int lfind(cp_dev *x, uint64_t h, int make)
{
    for (uint32_t i = 0; i < x->nl; i++)
        if (x->L[i].h == h) return (int)i;
    if (!make || x->nl >= 256) return -1;
    memset(&x->L[x->nl], 0, sizeof(x->L[0]));
    x->L[x->nl].h = h;
    return (int)x->nl++;
}

static void learn_write(cp_dev *x, const char *why)
{
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s.new", x->path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        VKB_WARN("dispatch barrier: mode 15: %s: can not write; the learned set is not kept", tmp);
        return;
    }
    fprintf(f, "# MaliBridge arm B mode 15 learned set (%s): H = barrier between repeats, I = none, P = barrier, learned again at the next start\n", why);
    uint32_t nh = 0, ni = 0, np = 0;
    for (uint32_t i = 0; i < x->nl; i++) {
        char c = x->L[i].state == 1 ? 'H' : x->L[i].state == 2 ? 'I' : 'P';
        nh += c == 'H', ni += c == 'I', np += c == 'P';
        fprintf(f, "%c h-%016llx %u %u %u %u\n", c, (unsigned long long)x->L[i].h, x->L[i].chains, x->L[i].haz, x->L[i].clean, x->L[i].unk);
    }
    fclose(f);
    rename(tmp, x->path);
    VKB_INFO("dispatch barrier: mode 15: learned set written (%s): %u hazard, %u independent, %u pending, to %s", why, nh, ni, np, x->path);
}

/* llk held: the learning's end (time, every hash classified), the set written, the tracking stopped */
static void learn_check(cp_dev *x, uint32_t id, uint64_t now)
{
    if (x->learned || !x->t0_ns || now - x->t0_ns < x->learn_ns) return;
    /* ends when: VKBRIDGE_LEARN_S passed, no new hash for half of it, every hash met has its chains, every hash the file left pending
     * was met and has them; or VKBRIDGE_LEARN_MAX_S (default 300 s) passed */
    int all = now - x->last_new_ns >= x->learn_ns / 2;
    for (uint32_t i = 0; i < x->nl; i++) all &= x->L[i].chains >= x->learn_chains || x->L[i].state;
    if (!all && now - x->t0_ns < x->max_ns) return;
    uint32_t nh = 0, ni = 0, np = 0;
    for (uint32_t i = 0; i < x->nl; i++) {
        if (x->L[i].state) continue;
        if (x->L[i].haz || x->L[i].unk) x->L[i].state = 1; /* a hazard or an edge it could not tell: the barrier */
        else x->L[i].state = x->L[i].chains >= x->learn_chains ? 2 : 3;
    }
    for (uint32_t i = 0; i < x->nl; i++) nh += x->L[i].state == 1, ni += x->L[i].state == 2, np += x->L[i].state == 3;
    __atomic_store_n(&x->learned, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&x->tracking, 0, __ATOMIC_RELEASE);
    VKB_INFO("dispatch barrier: device %u: mode 15: learning ended after %.1f s: %u hazard, %u independent, %u pending (fewer than %u chains); "
             "descriptor tracking OFF", id, (now - x->t0_ns) / 1e9, nh, ni, np, x->learn_chains);
    learn_write(x, "learned");
}

static void learn_load(cp_dev *x, uint32_t id)
{
    FILE *f = fopen(x->path, "r");
    if (!f) return;
    char line[200];
    uint32_t nh = 0, ni = 0, np = 0;
    while (fgets(line, sizeof(line), f)) {
        char c;
        unsigned long long h;
        unsigned ch = 0, hz = 0, cl = 0, un = 0;
        if (sscanf(line, "%c h-%llx %u %u %u %u", &c, &h, &ch, &hz, &cl, &un) < 2 || !h) continue;
        int k = lfind(x, h, 1);
        if (k < 0) break;
        x->L[k].state = c == 'H' ? 1 : c == 'I' ? 2 : 3;
        x->L[k].chains = ch, x->L[k].haz = hz, x->L[k].clean = cl, x->L[k].unk = un;
        /* pending: the barrier, NOT learned again (run 4: start B re-learned for 300 s = the tracking cost at every start);
         * delete the file to learn anew */
        nh += c == 'H', ni += c == 'I', np += c == 'P';
    }
    fclose(f);
    VKB_INFO("dispatch barrier: device %u: mode 15: learned set loaded from %s: %u hazard, %u independent, %u pending (barrier)%s", id, x->path, nh,
             ni, np, nh + ni + np ? " (no descriptor tracking this start; delete the file to learn again)" : " (empty: learning)");
    if (nh + ni + np) x->learned = 1;
}

/* mode 15 at a repeat of pipeline hash h (hz: the tracking's read/write verdict while learning): 1 = the barrier */
int vkb_learn_want(vkb_srv_table *t, uint64_t h, int hz)
{
    cp_dev *x = t && t->id < VKB_MAX_TABLES ? cdevs[t->id] : NULL;
    if (!x || !x->m15) return 1;
    if (!__atomic_load_n(&x->learned, __ATOMIC_ACQUIRE)) return hz != 0; /* mode 13's rule while learning */
    pthread_mutex_lock(&x->llk);
    int k = lfind(x, h, 0), want = 1;
    if (k >= 0 && x->L[k].state == 2) want = 0;
    else if (k < 0) {
        /* a pipeline the learning never met (a later place in the game): the barrier now, learned at the next start */
        k = lfind(x, h, 1);
        if (k >= 0) {
            x->L[k].state = 3;
            x->unlearned++;
            if (x->unlearned == 1 || !(x->unlearned & (x->unlearned - 1)))
                VKB_INFO("dispatch barrier: device %u: mode 15: h-%016llx not learned: the barrier; pending for the next start (%llu so far)",
                         t->id, (unsigned long long)h, (unsigned long long)x->unlearned);
            learn_write(x, "a pipeline not learned");
        }
    }
    pthread_mutex_unlock(&x->llk);
    return want;
}

void vkb_cprobe_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    const char *pr = vkb_srv_env("VKBRIDGE_CHAIN_PROBE"), *tr = vkb_srv_env("VKBRIDGE_DESC_TRACK"), *db = vkb_srv_env("VKBRIDGE_DISPATCH_BARRIER");
    const char *pn = vkb_srv_env("VKBRIDGE_DISPATCH_BARRIER_PROC");
    int probe = pr && *pr && strcmp(pr, "0");
    int track = probe || (tr && *tr && strcmp(tr, "0")) || (db && (!strcmp(db, "7") || !strcmp(db, "13") || !strcmp(db, "14"))) ||
                vkb_fcap_wanted(t); /* the frame capture (server_fcap.c) resolves heap indices through these tables */
    int m15 = db && !strcmp(db, "15");
    if (!track && !m15) return;
    if (pn && *pn && !(t->proc && !strcmp(t->proc->comm, pn)) && !vkb_fcap_wanted(t)) return;
    if (m15 && !track) {
        /* the repeat family's GPU gate (server_conn.c dispbar_gate): no learning (no tracking) where mode 15 adds nothing */
        const char *g = vkb_srv_env("VKBRIDGE_DISPATCH_BARRIER_GPUS");
        if (!g || !*g) g = "Mali-G925";
        int hit = 0;
        for (const char *q = g; *q && !hit;) {
            size_t n = strcspn(q, ",");
            char one[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
            snprintf(one, sizeof(one), "%.*s", (int)n, q);
            hit = !strcmp(one, "*") || (one[0] && t->pd && strstr(t->pd->name, one));
            q += n;
            if (*q) q++;
        }
        if (!hit) return;
    }
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkUpdateDescriptorSets || !dt->vkCmdBindDescriptorSets || !dt->vkCmdPushConstants || !dt->vkCreateImageView) return;
    pthread_mutex_lock(&dlk);
    if (!dtab) dtab = calloc((size_t)1 << DBITS, sizeof(dent));
    if (!vtab) vtab = calloc((size_t)1 << VBITS, sizeof(vent));
    if (!rtab) rtab = calloc(REFL, sizeof(refl));
    pthread_mutex_unlock(&dlk);
    cp_dev *x = calloc(1, sizeof(*x));
    if (!x || !dtab || !vtab || !rtab) {
        free(x);
        VKB_WARN("chain probe: device %u: out of memory; off", t->id);
        return;
    }
    pthread_mutex_init(&x->slk, NULL);
    pthread_mutex_init(&x->llk, NULL);
    x->on = 1, x->log = probe, x->tracking = 1;
    if (m15) {
        const char *ls = vkb_srv_env("VKBRIDGE_LEARN_S"), *lc = vkb_srv_env("VKBRIDGE_LEARN_CHAINS"), *dir = vkb_pcache_dir();
        double sec = ls && *ls ? atof(ls) : 20.0;
        x->learn_ns = (uint64_t)((sec > 0 ? sec : 20.0) * 1e9);
        const char *lm = vkb_srv_env("VKBRIDGE_LEARN_MAX_S");
        double mx = lm && *lm ? atof(lm) : 300.0;
        x->max_ns = (uint64_t)((mx > sec ? mx : 3 * (sec > 0 ? sec : 20.0)) * 1e9);
        x->learn_chains = lc && *lc ? (uint32_t)atoi(lc) : 16;
        if (!x->learn_chains) x->learn_chains = 1;
        char uu[40];
        int o = 0;
        for (int i = 0; t->pd && i < 8; i++) o += snprintf(uu + o, sizeof(uu) - (size_t)o, "%02x", t->pd->uuid[i]);
        if (!o) snprintf(uu, sizeof(uu), "nogpu");
        snprintf(x->path, sizeof(x->path), "%s/mode15-%s-%s.learn", dir && *dir ? dir : ".", uu, t->proc ? t->proc->comm : "proc");
        x->m15 = 1;
        learn_load(x, t->id);
        if (x->learned && !track) {
            x->tracking = 0; /* nothing to learn: no wrapper at all */
            cdevs[t->id] = x;
            return;
        }
    }
    const char *nn = vkb_srv_env("VKBRIDGE_CHAIN_PROBE_N");
    x->nmax = nn && *nn ? atoi(nn) : 1;
    if (x->nmax < 1) x->nmax = 1;
    parse_list(vkb_srv_env("VKBRIDGE_CHAIN_PROBE_HASHES"), x->list, x->list_key, &x->nlist);
    x->upd = dt->vkUpdateDescriptorSets, dt->vkUpdateDescriptorSets = cp_UpdateDescriptorSets;
    if (dt->vkBindBufferMemory) x->bbm = dt->vkBindBufferMemory, dt->vkBindBufferMemory = cp_BindBufferMemory;
    if (dt->vkCreateBuffer) x->cb = dt->vkCreateBuffer, dt->vkCreateBuffer = cp_CreateBuffer;
    if (dt->vkBindBufferMemory2) x->bbm2 = dt->vkBindBufferMemory2, dt->vkBindBufferMemory2 = cp_BindBufferMemory2;
    if (dt->vkAllocateDescriptorSets) x->alloc = dt->vkAllocateDescriptorSets, dt->vkAllocateDescriptorSets = cp_AllocateDescriptorSets;
    __atomic_store_n(&track_global, 1, __ATOMIC_RELEASE);
    if (dt->vkUpdateDescriptorSetWithTemplate) x->tmpl = dt->vkUpdateDescriptorSetWithTemplate, dt->vkUpdateDescriptorSetWithTemplate = cp_UpdateDescriptorSetWithTemplate;
    x->civ = dt->vkCreateImageView, dt->vkCreateImageView = cp_CreateImageView;
    if (dt->vkCreateBufferView) x->cbv = dt->vkCreateBufferView, dt->vkCreateBufferView = cp_CreateBufferView;
    x->bds = dt->vkCmdBindDescriptorSets, dt->vkCmdBindDescriptorSets = cp_CmdBindDescriptorSets;
    if (dt->vkCmdBindDescriptorSets2) x->bds2 = dt->vkCmdBindDescriptorSets2, dt->vkCmdBindDescriptorSets2 = cp_CmdBindDescriptorSets2;
    x->pc = dt->vkCmdPushConstants, dt->vkCmdPushConstants = cp_CmdPushConstants;
    if (dt->vkCmdDispatch) x->disp = dt->vkCmdDispatch, dt->vkCmdDispatch = cp_CmdDispatch;
    if (dt->vkCmdDispatchBase) x->dispb = dt->vkCmdDispatchBase, dt->vkCmdDispatchBase = cp_CmdDispatchBase;
    if (dt->vkCmdDispatchIndirect) x->dispi = dt->vkCmdDispatchIndirect, dt->vkCmdDispatchIndirect = cp_CmdDispatchIndirect;
    cdevs[t->id] = x;
    if (probe) {
        pthread_mutex_lock(&spv_lk);
        if (!spv_global) {
            const char *sl = vkb_srv_env("VKBRIDGE_CHAIN_PROBE_SPV"), *sm = vkb_srv_env("VKBRIDGE_CHAIN_PROBE_SPV_MAX");
            parse_list(sl && *sl ? sl : "h-c26507271afdea65,h-bb9c75e84ace6cc0,h-6d3171c6da1a331f,h-7b342369b6f2dd33", spv_list, spv_isk, &spv_n);
            if (sm && *sm) spv_max = atol(sm);
            __atomic_store_n(&spv_global, spv_n > 0, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&spv_lk);
    }
    VKB_INFO("chain probe: device %u (%s): descriptor tracking on%s; %u hash(es) listed, %d chain(s) per hash, %u SPIR-V module(s) to save",
             t->id, t->proc ? t->proc->comm : "?", probe ? ", chains logged per distinct compute hash (VKBRIDGE_CHAIN_PROBE)" : " (no chain lines)",
             x->nlist, x->nmax, probe ? spv_n : 0);
}

static void stats(uint32_t id, cp_dev *x, const char *when)
{
    pthread_mutex_lock(&dlk);
    VKB_INFO("chain probe: device %u%s: %llu descriptor writes, %llu copies (%llu from elements not seen), %llu template updates not followed, "
             "%llu views, %llu evictions, %u descriptor arrays; %u heap sets, %u dense arrays, %llu pages, %llu beyond 2^20; %u hash(es) sampled, "
             "%llu chain(s) logged",
             id, when, (unsigned long long)n_writes, (unsigned long long)n_copies, (unsigned long long)n_copy_unknown,
             (unsigned long long)n_tmpl, (unsigned long long)n_views, (unsigned long long)n_evict, narr, nheaps, ndarr,
             (unsigned long long)n_pages, (unsigned long long)n_beyond, x->nsampled, (unsigned long long)x->chains_logged);
    pthread_mutex_unlock(&dlk);
}

void vkb_cprobe_device_destroy(vkb_srv_table *t)
{
    cp_dev *x = t && t->id < VKB_MAX_TABLES ? cdevs[t->id] : NULL;
    if (!x) return;
    stats(t->id, x, "");
    if (x->m15) { /* a device that ends while learning: what it learned is kept (unfinished ones pending) */
        pthread_mutex_lock(&x->llk);
        if (!x->learned && x->nl) learn_check(x, t->id, x->t0_ns + x->max_ns);
        pthread_mutex_unlock(&x->llk);
    }
    /* the wrappers stay in the going table; a later device of the process keeps the shared tables */
    x->on = 0;
}

int vkb_cprobe_on(const vkb_srv_table *t)
{
    return t && t->id < VKB_MAX_TABLES && cdevs[t->id] && cdevs[t->id]->on && __atomic_load_n(&cdevs[t->id]->tracking, __ATOMIC_ACQUIRE);
}

void vkb_cprobe_replay_begin(void)
{
    tl.cb = vkb_srv_replay_cb;
    memset(tl.sets, 0, sizeof(tl.sets));
    tl.pcv = 0, tl.have_prev = 0, tl.nacc = 0, tl.acc_over = 0, tl.log_left = 0;
}

/* a buffer range -> its memory range, when the buffer's bind was seen; dlk held */
static void to_mem(res *r)
{
    if (r->kind != 2) return;
    vent *m = vfind(r->obj ^ 0x8000000000000000ull, 0);
    if (!m || (m->buf != 2 && m->buf != 3)) return;
    if (r->a1 == ~0ull && m->a1) r->a1 = m->a1; /* VK_WHOLE_SIZE: to the buffer's end */
    if (m->buf != 2) return;
    r->obj = m->obj | 1, r->a0 += m->a0, r->a1 = r->a1 == ~0ull ? ~0ull : r->a1 + m->a0; /* | 1: never equal to a buffer handle */
}

/* entry -> resource; dlk held */
static int to_res(const dent *e, res *r)
{
    memset(r, 0, sizeof(*r));
    uint32_t t = e->type;
    if (t <= 3 || t == 10 || t == 4 || t == 5) {
        vent *v = vfind(e->obj, 0);
        r->w = t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        r->r = 1;
        if (!v) return r->kind = 3, r->obj = e->obj, 1;
        r->kind = v->buf ? 2 : 1, r->obj = v->obj, r->a0 = v->a0, r->a1 = v->a1, r->l0 = v->l0, r->l1 = v->l1;
        to_mem(r);
        return 1;
    }
    if (t >= 6 && t <= 9) {
        r->kind = 2, r->obj = e->obj, r->a0 = e->off, r->a1 = e->range == VK_WHOLE_SIZE ? ~0ull : e->off + e->range;
        r->l0 = 0, r->l1 = 1;
        r->w = t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        r->r = 1;
        to_mem(r);
        return 1;
    }
    return 0;
}

static int overlap(const res *a, const res *b)
{
    if (a->kind != b->kind || a->kind == 3 || a->obj != b->obj) return 0;
    return a->a0 < b->a1 && b->a0 < a->a1 && a->l0 < b->l1 && b->l0 < a->l1;
}

/* 1 hazard, 0 none, -1 unknown; *what: RAW / WAR / WAW (RAW and WAR before WAW); waw 0: write-after-write alone is no hazard */
static int hazard(const drec *c, const char **what, int waw)
{
    *what = "";
    if (tl.acc_over) return *what = "over", -1; /* also: an earlier dispatch since the barrier resolved nothing */
    if (!tl.nacc) return 0;                     /* nothing since the barrier */
    int unk = 0, ww = 0;
    for (uint32_t i = 0; i < c->nr; i++) {
        if (c->r[i].kind == 3) unk = 1;
        for (uint32_t j = 0; j < tl.nacc; j++) {
            const res *a = &tl.acc[j], *b = &c->r[i];
            if (a->kind == 3) unk = 1;
            if (!overlap(b, a)) continue;
            if ((b->r && a->w) || (b->w && a->r)) {
                *what = (b->r && a->w) ? "RAW" : "WAR";
                return 1;
            }
            if (b->w && a->w) ww = 1;
        }
    }
    if (ww && waw) return *what = "WAW", 1;
    if (!c->nr) return *what = "unresolved", -1;
    if (unk) return *what = "view?", -1;
    return 0;
}

int vkb_cprobe_pre(int same_chain, uint64_t h, int keep, int raw_only)
{
    drec *c = &tl.cur;
    memset(c, 0, sizeof(*c));
    if (!same_chain) tl.have_prev = 0;
    if (!same_chain && !keep) tl.nacc = 0, tl.acc_over = 0;
    for (uint32_t i = 0; i < PC_WORDS && c->npc < WORDS; i++)
        if (tl.pcv & (1u << i)) c->pc[c->npc++] = tl.pc[i];
    uint32_t na = __atomic_load_n(&narr, __ATOMIC_ACQUIRE);
    pthread_mutex_lock(&dlk);
    const refl *rf = refl_of(h);
    for (uint32_t i = 0; i < PC_WORDS && c->nw < WORDS; i++) {
        if (!(tl.pcv & (1u << i))) continue;
        uint32_t v = tl.pc[i];
        wres *w = &c->w[c->nw++];
        w->word = i, w->val = v, w->ri = -1;
        if (v >= (1u << 22)) continue; /* not a heap index */
        const dent *best = NULL;
        uint32_t bset = 0, other = 0;
        for (uint32_t a = 0; a < na; a++) {
            uint32_t si = 0;
            while (si < 8 && tl.sets[si] != arr[a].set) si++;
            const dent *e = dfind(arr[a].set, arr[a].binding, v, 0);
            int ok = si < 8;
            if (ok && rf) {
                uint32_t pr = si << 16 | (arr[a].binding & 0xffff), q = 0;
                while (q < rf->n && rf->pair[q] != pr) q++;
                ok = q < rf->n;
            }
            if (e && !ok) other++;
            if (ok && e && (!best || e->seq > best->seq)) best = e, bset = si;
        }
        w->other = other;
        if (!best || best->absent) continue;
        w->type = best->type, w->set_idx = bset, w->binding = best->binding;
        if (c->nr < RES && to_res(best, &c->r[c->nr])) {
            if (rf) { /* what the module's code does through that binding */
                uint32_t pr = bset << 16 | (best->binding & 0xffff), q = 0;
                while (q < rf->n && rf->pair[q] != pr) q++;
                uint8_t f = q < rf->n ? rf->acc[q] : 3;
                c->r[c->nr].r = (f & 1) != 0, c->r[c->nr].w = (f & 2) != 0;
                w->used = f;
            }
            w->ri = (int)c->nr++;
        }
    }
    pthread_mutex_unlock(&dlk);
    const char *what = "", *rw = "";
    int check = same_chain || keep;
    c->verdict = check ? hazard(c, &what, 1) : 0;
    c->rverdict = check ? hazard(c, &rw, 0) : 0;
    snprintf(c->what, sizeof(c->what), "%s", check ? what : "");
    return raw_only ? c->rverdict : c->verdict;
}

void vkb_cprobe_barrier(void) { tl.nacc = 0, tl.acc_over = 0; }

static const char *tname(uint32_t t)
{
    static const char *n[] = {"sampler", "combined", "sampled-img", "storage-img", "uniform-texel", "storage-texel", "ubo", "ssbo",
                              "ubo-dyn", "ssbo-dyn", "input-att"};
    return t < 11 ? n[t] : "?";
}

static void log_rec(int dev, const drec *r, unsigned k)
{
    char line[1500];
    int o = snprintf(line, sizeof(line), "chain probe: device %d: h-%016llx dispatch %u: groups %u %u %u%s | push", dev, (unsigned long long)tl.log_h, k,
                     r->gx, r->gy, r->gz, r->indirect ? " (indirect)" : "");
    for (uint32_t i = 0; i < r->npc && o < (int)sizeof(line) - 16; i++) o += snprintf(line + o, sizeof(line) - (size_t)o, " 0x%x", r->pc[i]);
    o += snprintf(line + o, sizeof(line) - (size_t)o, " |");
    for (uint32_t i = 0; i < r->nw && o < (int)sizeof(line) - 160; i++) {
        const wres *w = &r->w[i];
        if (w->ri < 0) {
            o += w->other ? snprintf(line + o, sizeof(line) - (size_t)o, " [w%u 0x%x: - (in %u array(s) not bound or not declared)]", w->word, w->val, w->other)
                          : snprintf(line + o, sizeof(line) - (size_t)o, " [w%u 0x%x: -]", w->word, w->val);
            continue;
        }
        const res *s = &r->r[w->ri];
        if (s->kind == 1)
            o += snprintf(line + o, sizeof(line) - (size_t)o, " [w%u 0x%x: set %u b%u %s img 0x%llx mip %llu+%llu layer %u+%u%s]", w->word, w->val,
                          w->set_idx, w->binding, tname(w->type), (unsigned long long)s->obj, (unsigned long long)s->a0,
                          (unsigned long long)(s->a1 - s->a0), s->l0, s->l1 - s->l0, s->w ? (w->used && s->r ? " RW" : " W") : (w->used && !s->r ? " -" : ""));
        else if (s->kind == 2)
            o += snprintf(line + o, sizeof(line) - (size_t)o, " [w%u 0x%x: set %u b%u %s buf 0x%llx off %llu size %lld%s]", w->word, w->val,
                          w->set_idx, w->binding, tname(w->type), (unsigned long long)s->obj, (unsigned long long)s->a0,
                          s->a1 == ~0ull ? -1ll : (long long)(s->a1 - s->a0), s->w ? (w->used && s->r ? " RW" : " W") : (w->used && !s->r ? " -" : ""));
        else
            o += snprintf(line + o, sizeof(line) - (size_t)o, " [w%u 0x%x: set %u b%u %s view 0x%llx not seen]", w->word, w->val, w->set_idx,
                          w->binding, tname(w->type), (unsigned long long)s->obj);
    }
    if (k > 1)
        snprintf(line + o, sizeof(line) - (size_t)o, " | %s%s%s%s", r->verdict > 0 ? "hazard " : r->verdict < 0 ? "unknown (" : "independent",
                 r->verdict ? r->what : "", r->verdict < 0 ? ")" : "",
                 r->verdict > 0 && r->rverdict == 0 ? " (write-after-write only)" : "");
    VKB_INFO("%s", line);
}

static void dist_note(const drec *r)
{
    for (uint32_t i = 0; i < r->nr; i++) {
        uint64_t o = r->r[i].obj;
        uint32_t j = 0;
        while (j < tl.ndist && tl.dist[j] != o) j++;
        if (j == tl.ndist && tl.ndist < 32) tl.dist[tl.ndist++] = o, tl.nimg += r->r[i].kind == 1, tl.nbuf += r->r[i].kind == 2;
    }
}

static void edge_note(const drec *r)
{
    if (r->verdict > 0) {
        tl.e_haz++;
        if (!strcmp(r->what, "RAW")) tl.e_raw++;
        else if (!strcmp(r->what, "WAR")) tl.e_war++;
        else tl.e_waw++;
    } else if (r->verdict < 0) tl.e_unk++;
    else tl.e_clean++;
}

void vkb_cprobe_post(vkb_srv_table *t, uint64_t h, uint64_t k, uint64_t pipeline, unsigned clen, uint32_t cmd)
{
    drec *c = &tl.cur;
    c->gx = tl.gx, c->gy = tl.gy, c->gz = tl.gz, c->indirect = tl.indirect;
    cp_dev *x = t && t->id < VKB_MAX_TABLES ? cdevs[t->id] : NULL;
    if (x && x->m15 && !x->learned && h) {
        uint64_t now = mono_ns();
        pthread_mutex_lock(&x->llk);
        if (!x->t0_ns) x->t0_ns = now, x->last_new_ns = now;
        if (clen >= 2) {
            uint32_t had = x->nl;
            int k = lfind(x, h, 1);
            if (x->nl != had) x->last_new_ns = now;
            if (k >= 0 && !x->L[k].state) {
                x->L[k].chains += clen == 2;
                if (c->rverdict > 0) x->L[k].haz++;
                else if (c->rverdict < 0) x->L[k].unk++;
                else x->L[k].clean++;
            }
        }
        if (clen == 1) learn_check(x, t->id, now);
        pthread_mutex_unlock(&x->llk);
    }
    if (x && clen == 1) { /* the tracking's counts every 10 s (a game killed at the end prints no device-end line) */
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, last = __atomic_load_n(&x->stat_ns, __ATOMIC_RELAXED);
        if (now - last >= 10000000000ull && __atomic_compare_exchange_n(&x->stat_ns, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && last)
            stats(t->id, x, " (so far)");
        else if (!last) __atomic_store_n(&x->stat_ns, now, __ATOMIC_RELAXED);
    }
    if (x && x->log && !tl.log_left && clen == 2 && tl.have_prev && (!x->nlist || list_has(x->list, x->list_key, x->nlist, h, k))) {
        int go = 0;
        pthread_mutex_lock(&x->slk);
        uint32_t i = 0;
        while (i < x->nsampled && x->sampled[i].h != h) i++;
        if (i == x->nsampled && i < SAMPLED) x->sampled[i].h = h, x->sampled[i].n = 0, x->nsampled++;
        if (i < x->nsampled && x->sampled[i].n < (uint32_t)x->nmax) x->sampled[i].n++, go = 1, x->chains_logged++;
        pthread_mutex_unlock(&x->slk);
        if (go) {
            tl.log_left = LOG_MAX, tl.log_h = h, tl.log_k = k, tl.log_dev = (int)t->id;
            tl.e_haz = tl.e_clean = tl.e_unk = tl.e_raw = tl.e_war = tl.e_waw = 0, tl.ndist = tl.nimg = tl.nbuf = 0;
            VKB_INFO("chain probe: device %u: h-%016llx (k-%016llx) pipeline %p: a chain at its 2nd dispatch (command %u); its dispatches "
                     "(at most %d), each push word looked up as a heap index:",
                     t->id, (unsigned long long)h, (unsigned long long)k, (void *)(uintptr_t)pipeline, cmd, LOG_MAX);
            dist_note(&tl.prev);
            log_rec(tl.log_dev, &tl.prev, 1);
            tl.log_left--;
        }
    }
    if (tl.log_left) { /* -1: past the lines' limit, still counted for the chain's end line */
        dist_note(c);
        if (clen > 1) edge_note(c);
        if (tl.log_left > 0) {
            log_rec(tl.log_dev, c, clen);
            if (--tl.log_left == 0) tl.log_left = -1;
        }
    }
    if (!c->nr) tl.acc_over = 1; /* what it touched is not known: the next one can not be told independent */
    for (uint32_t i = 0; i < c->nr; i++) {
        uint32_t j = 0;
        while (j < tl.nacc && memcmp(&tl.acc[j], &c->r[i], sizeof(res))) j++;
        if (j < tl.nacc) continue;
        if (tl.nacc < ACC) tl.acc[tl.nacc++] = c->r[i];
        else tl.acc_over = 1;
    }
    tl.prev = *c, tl.have_prev = 1;
}

void vkb_cprobe_chain_end(const char *why, unsigned clen)
{
    if (!tl.log_left) return;
    VKB_INFO("chain probe: device %d: h-%016llx (k-%016llx) chain ended (%s) after %u dispatches: %u edge(s) with a hazard (RAW %u, WAR %u, "
             "WAW %u), %u independent, %u unknown; %u image(s), %u buffer(s)",
             tl.log_dev, (unsigned long long)tl.log_h, (unsigned long long)tl.log_k, why, clen, tl.e_haz, tl.e_raw, tl.e_war, tl.e_waw,
             tl.e_clean, tl.e_unk, tl.nimg, tl.nbuf);
    tl.log_left = 0;
}

/* fcap (server_fcap.c): what push words name in the bound sets. Each word below 2^22 is a heap index: elements [v, v + span) of every
 * array (set, binding) seen written whose set is bound (narrowed to the pairs the modules declare, when known); the newest entry of an
 * element is the live one. Sets that are not heaps: their elements 0-7 (word 0xffff). */
uint32_t vkb_cprobe_lookup(const uint64_t *mods, uint32_t nmods, const uint64_t *sets, const uint32_t *words, const uint8_t *widx, uint32_t nw,
                           uint32_t span, vkb_cprobe_hit *out, uint32_t max)
{
    if (!__atomic_load_n(&track_global, __ATOMIC_ACQUIRE) || !dtab || !sets) return 0;
    uint32_t na = __atomic_load_n(&narr, __ATOMIC_ACQUIRE), n = 0;
    pthread_mutex_lock(&dlk);
    const refl *rf[4] = {NULL, NULL, NULL, NULL};
    int known = 0;
    for (uint32_t m = 0; m < nmods && m < 4; m++) rf[m] = refl_of(mods[m]), known |= rf[m] != NULL;
    for (uint32_t a = 0; a < na && n < max; a++) {
        uint32_t si = 0;
        while (si < 8 && sets[si] != arr[a].set) si++;
        if (si == 8 || !arr[a].set) continue;
        uint32_t pr = si << 16 | (arr[a].binding & 0xffff);
        uint8_t acc = 0;
        int decl = !known;
        for (uint32_t m = 0; m < nmods && m < 4; m++)
            if (rf[m])
                for (uint32_t q = 0; q < rf[m]->n; q++)
                    if (rf[m]->pair[q] == pr) decl = 1, acc |= rf[m]->acc[q];
        if (!decl) continue;
        int heap = is_heap(arr[a].set);
        for (uint32_t w = 0; w < (heap ? nw : 1) && n < max; w++) {
            uint32_t v = heap ? words[w] : 0, cnt = heap ? span : 8;
            if (heap && v >= (1u << 22)) continue;
            for (uint32_t e = v; e < v + cnt && n < max; e++) {
                const dent *d = dfind(arr[a].set, arr[a].binding, e, 0);
                if (!d) continue;
                vkb_cprobe_hit *h = &out[n++];
                memset(h, 0, sizeof(*h));
                h->word = heap ? widx[w] : 0xffff, h->elem = e, h->set_idx = si, h->binding = arr[a].binding, h->type = d->type;
                h->absent = d->absent, h->obj = d->obj, h->acc = acc;
                res r;
                if (!d->absent && to_res(d, &r)) {
                    h->kind = r.kind;
                    if (r.kind == 1 || r.kind == 3) h->obj2 = r.obj, h->a0 = r.a0, h->a1 = r.a1, h->l0 = r.l0, h->l1 = r.l1;
                    if (r.kind == 2) h->obj2 = d->type >= 6 ? d->obj : r.obj, h->a0 = d->type >= 6 ? d->off : r.a0,
                                     h->a1 = d->type >= 6 ? (d->range == VK_WHOLE_SIZE ? ~0ull : d->off + d->range) : r.a1;
                    const vent *vv = d->type <= 5 || d->type == 10 ? vfind(d->obj, 0) : NULL;
                    if (vv) h->fmt = vv->fmt;
                }
            }
        }
    }
    pthread_mutex_unlock(&dlk);
    return n;
}
