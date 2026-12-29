/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * VKBRIDGE_DESC_GROW=1 (low-memory step 3, off by default): vkd3d-proton's descriptor heap sets made as big as they are
 * written, not as big as the heap.
 *
 * Without VK_EXT_mutable_descriptor_type (Mali) vkd3d-proton makes five or six update-after-bind sets per
 * CBV_SRV_UAV heap, each with the heap's NumDescriptors as its variable count, for shader-visible AND CPU-only
 * heaps, and zero-fills each with one write over its whole count (vkd3d resource.c d3d12_descriptor_heap_
 * create_descriptor_set / _zero_initialize). The Mali driver takes GPU pages for every descriptor a set is
 * made for: RE Village's start on the Mali-G720 made 40 sets of 1,000,000 (8 heaps) = 1198 MB of the driver's
 * pages in 3 s (low-memory step 2 D1), the step before the 8 GB launch kill; with the sets cut to 262,144 the same
 * start took 319 MB (D2) - and drew black, since writes past the cut were dropped. A cut is no fix.
 *
 * Here no write is ever dropped. A big variable-count set (65,536 or more) whose layout no pipeline layout has
 * named yet is made with DG_START descriptors in the app's pool; that driver set stays the app's handle (its
 * "identity"). A write or copy reaching past the set's size first grows it: a set twice as big (or as big as
 * the reach) from a pool of the bridge's own, the old contents moved by one driver copy, and - where the app
 * null-filled the set itself - nulls written over the new part, as the app did. A null write past the size
 * (vkd3d's zero-fill) is kept as "the rest is null", not made. A copy from past a set's size where the rest is
 * null becomes a null write. A set bound to a command buffer is grown to its whole count first, so a bound set
 * is always as the app asked (vkd3d binds only shader-visible heaps' sets; their layouts are in its root
 * signatures' pipeline layouts, so they are mostly made whole from the start). Copies stay driver copies: what
 * the driver held is what it copies, stale descriptors included. Template updates on a small set grow it whole.
 *
 * Cost per call (DGFAST, 2026-11-23): vkd3d copies and writes descriptors one at a time all frame long (RE Village ~85k calls
 * a second on the one ordered stream), so the steady path is kept to one table lookup per handle and, when a tracked set that
 * can still grow is involved, one reader mark (dg_rd: a per-thread sequence, odd while inside; no shared write, no lock) and a
 * look at the set's `growing` flag; a call whose sets were never moved and reach nothing past their size goes to the driver as
 * the app made it. A growth raises `growing`, waits until every thread that was inside has left (rd_wait), moves the set and
 * lowers it; a call that meets a growing set waits on the set's mutex and starts over. A call naming a grown set gets the grown
 * handles (one struct copied for a single write/copy). Never re-entered from beneath (the layers below call the driver only).
 * Before: a pthread rwlock per set, three to four lookups per handle, a sort and a copy of the call: over a fake driver +19 ns
 * (write into a small CPU heap set), +23 (copy from it), +59 (4 copies) a call, now +4, +6, +12; through the bridge on
 * lavapipe the copy went from +27 % wall to +7-9 % (descgrow_unit, dgspeed_test).
 *
 * VKBRIDGE_SV_SIZE=1 (SVSIZE P1, 2026-11-23, off by default; acts only with VKBRIDGE_DESC_GROW=1): LEARN AND LOG ONLY. The sets
 * made whole because a pipeline layout names their layout (vkd3d's shader-visible heaps: 30 of RE Village's 31 sets of 1,000,000
 * with DESC_GROW, ~29.5 MB of the Mali driver's pages each) are put in the table as full sets (handle unchanged, never grown, the
 * driver gets every call as without the switch) and watched: per set the highest element written or copied into (vkd3d's
 * zero-fill left out), whether it was bound and when first; per layout signature (a hash of its bindings, never a handle) and per
 * heap ordinal (the Nth set of that layout on the device). A line per layout at each power of two the reach passes (from 16384),
 * every 30 s when something changed and at the device's end, and <cache dir>/svsize-<program>.txt (tmp + rename; the reach only
 * grows over sessions; a session is "long" when the device lived VKBRIDGE_SV_SIZE_LONG_S, default 300 s, past its first bind of
 * such a set). The table says what sizing them by their reach could save; nothing is
 * resized here. Off: one branch per call (g->sv_on).
 *
 * Placement: over the null descriptors (server_nulldesc.c sees our null writes and gives them its stand-ins and
 * maps our sets to their layouts), beneath the client's set names (server_dsmap.c) - the handles above are the
 * identities, those beneath the driver's sets as they are now.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sched.h>
#include <unistd.h>

#define DG_BIG 65536u      /* variable counts from here are grown on demand */
#define DG_START 16384u    /* what such a set is made with */
#define DG_SLOTS 4096u     /* set lookup table (lock-free reads); at most DG_SLOTS / 2 sets are made small, so a slot is always free */
#define DG_LBUCKETS 256u
#define DG_NULL_CHUNK 65536u
#define DG_LINES 64
#define DG_SV_SIGS 64      /* VKBRIDGE_SV_SIZE: layout signatures a device keeps (vkd3d: ~5-6) */
#define DG_SV_MAX 256u     /* watched sets at most (vkd3d: 5 a shader-visible heap); they have their own share of the table */
#define DG_SV_ORDS 64u     /* heap ordinals kept per signature */
#define DG_SV_LINES 160
#define DG_SV_MB_PER_M 30.0 /* the Mali driver's pages per million descriptors of a set (u-L3-B2 srv.log:2343/2348/2355) */

typedef struct dg_sv {          /* one layout signature (VKBRIDGE_SV_SIZE): under g->lock unless said */
    uint64_t sig;
    uint32_t type, asked;       /* the variable binding's type; the largest count asked (this session, else the file's) */
    uint32_t made, nbound;      /* sets made this session (the next one's heap ordinal), sets bound */
    uint64_t made_asked;        /* descriptors those sets asked for */
    double first_bind;          /* ms after the device was made; < 0: none */
    uint32_t reach_dead;        /* the reach of its sets already freed */
    uint32_t p2;                /* bits of the highest reach logged (atomic) */
    uint32_t tmpl;              /* template updates into its sets (reach not seen; atomic) */
    uint64_t ord_bound;         /* heap ordinals bound this session */
    uint32_t f_reach, f_bound;  /* the file's (sessions before) */
    uint32_t l_reach, l_made, l_bound; /* as last logged */
} dg_sv;

typedef struct dg_layout {
    VkDescriptorSetLayout app;  /* the app's handle (key while it lives) */
    VkDescriptorSetLayout own;  /* our copy, made when the app destroys its layout while sets remain */
    int alive, in_pl;           /* app layout alive; named in a pipeline layout */
    uint32_t refs;              /* the app's layout while alive + each set record */
    VkDescriptorSetLayoutCreateFlags flags;
    uint32_t n;
    int var;                    /* index of the variable-count binding */
    dg_sv *sv;                  /* VKBRIDGE_SV_SIZE: its signature's record, or NULL */
    VkDescriptorSetLayoutBinding *b;
    VkDescriptorBindingFlags *bf;
    struct dg_layout *next;
} dg_layout;

typedef struct dg_set {
    VkDescriptorSet id;         /* the app's handle: the driver set made in its pool */
    VkDescriptorPool app_pool;
    dg_layout *L;
    uint32_t asked;             /* the variable count the app asked for */
    uint32_t vbind;             /* the variable binding's number (L->b[L->var].binding, kept here for the per-call checks) */
    uint32_t cap;               /* the variable count of the driver set now (read inside a reader mark, or by the grower) */
    VkDescriptorSet real;       /* the driver set now (== id until grown) */
    VkDescriptorPool own_pool;  /* real's pool when grown */
    int init_null;              /* the app null-filled the variable binding past cap: the rest is null */
    int bound;
    int full;                   /* cap == asked: no more growth; real and cap never change again (read without a mark) */
    int in_table;
    int growing;                /* a growth is moving the set: callers wait on mu (set and cleared under mu) */
    pthread_mutex_t mu;         /* held by a growth */
    int watch;                  /* VKBRIDGE_SV_SIZE: a whole set from a layout a pipeline layout named, watched (full, real == id) */
    uint32_t ord;               /* its heap ordinal (watched) */
    dg_sv *sv;                  /* its signature (watched) */
    struct dg_set *next;
    uint32_t reach __attribute__((aligned(64))); /* watched: the end of the highest element written / copied into; its own line */
} dg_set;

typedef struct vkb_dgrow {
    pthread_mutex_t lock;
    uint32_t dev_id;
    dg_layout *layouts[DG_LBUCKETS];
    dg_set *all;
    uint32_t nset;              /* read without the lock: 0 = nothing to look up */
    uint32_t nlive;             /* records + sets being made small (under the lock): kept under DG_SLOTS / 2 */
    uint32_t noverflow;         /* sets the table had no slot for, found by the list (never: nlive keeps a slot free) */
    struct { uint64_t key; dg_set *rec; } slot[DG_SLOTS];
    /* totals */
    uint64_t made, grown, whole_bind, whole_tmpl, null_kept, null_copies, full_from_start, failed, table_full;
    uint64_t asked_sum, held_sum; /* variable descriptors asked / held by the driver now, over live grown-on-demand sets */
    int told;
    PFN_vkCreateDescriptorSetLayout create_dsl;
    PFN_vkDestroyDescriptorSetLayout destroy_dsl;
    PFN_vkCreatePipelineLayout create_pl;
    PFN_vkCreateDescriptorPool create_pool;
    PFN_vkDestroyDescriptorPool destroy_pool;
    PFN_vkResetDescriptorPool reset_pool;
    PFN_vkAllocateDescriptorSets allocate;
    PFN_vkFreeDescriptorSets free_sets;
    PFN_vkUpdateDescriptorSets update;
    PFN_vkUpdateDescriptorSetWithTemplate update_tmpl;
    PFN_vkCmdBindDescriptorSets bind;
    PFN_vkCmdBindDescriptorSets2 bind2;
    /* VKBRIDGE_SV_SIZE=1 */
    int sv_on;                  /* read on every call: one branch when off */
    dg_sv *sv;                  /* DG_SV_SIGS records (calloc'd when on) */
    uint32_t nsv, nwatch, sv_over, sv_lines;
    double t0, first_bind;      /* now_ms() at the device's start; its first bind of a watched set (ms after t0, < 0 none) */
    double long_ms, last_log, last_save;
    int dirty, long_counted;
    uint32_t f_long, f_fired;   /* the file at the start */
    int f_found;
    char sv_file[520];
} vkb_dgrow;

static vkb_dgrow *states[4096];
static int told_lines;

static vkb_dgrow *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < 4096 ? states[t->id] : NULL;
}

/* the hot calls: the table and this thread's reader mark from one thread-local lookup (emulated TLS on the device) */
static inline vkb_dgrow *cur_tl(vkb_srv_tls **tl)
{
    vkb_srv_tls *p = *tl = &vkb_srv_tl;
    vkb_srv_table *t = p->table;
    return t && t->id < 4096 ? states[t->id] : NULL;
}

static unsigned hk(uint64_t k)
{
    k ^= k >> 31;
    k *= 0x94d049bb133111ebull;
    return (unsigned)(k >> 40);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static uint64_t fnv(uint64_t h, uint32_t v)
{
    for (int i = 0; i < 4; i++, v >>= 8) h = (h ^ (v & 0xff)) * 0x100000001b3ull;
    return h;
}

/* VKBRIDGE_SV_SIZE: a layout's signature - its flags, bindings (number, type, count, binding flags); never a handle */
static uint64_t layout_sig(const VkDescriptorSetLayoutCreateInfo *ci, const VkDescriptorBindingFlags *bf)
{
    uint64_t h = fnv(fnv(0xcbf29ce484222325ull, ci->flags), ci->bindingCount);
    for (uint32_t i = 0; i < ci->bindingCount; i++)
        h = fnv(fnv(fnv(fnv(h, ci->pBindings[i].binding), (uint32_t)ci->pBindings[i].descriptorType), ci->pBindings[i].descriptorCount), bf[i]);
    return h;
}

/* under g->lock: the signature's record (made when missing; NULL when the device has DG_SV_SIGS already) */
static dg_sv *sv_get(vkb_dgrow *g, uint64_t sig)
{
    for (uint32_t i = 0; i < g->nsv; i++)
        if (g->sv[i].sig == sig) return &g->sv[i];
    if (g->nsv >= DG_SV_SIGS) return NULL;
    dg_sv *v = &g->sv[g->nsv++];
    memset(v, 0, sizeof(*v));
    v->sig = sig;
    v->first_bind = -1;
    return v;
}

/* ------------------------------------------------------------------ reader marks (no lock on the steady path) */

/* One per thread that has called in (kept for the process: 64 bytes a thread, walked only by a growth). seq is odd while the thread is inside a call that uses a
 * tracked set's real/cap; only its thread writes it. A growth sets the set's `growing` (seq_cst), then waits for every odd seq
 * it sees to change: a thread that entered before has left, one that enters after sees `growing` (seq_cst store, then load:
 * one of the two sees the other's store) and backs off. */
typedef struct dg_rd {
    uint64_t seq;
    struct dg_rd *next;
} __attribute__((aligned(64))) dg_rd;

static dg_rd *rd_head;
static pthread_mutex_t rd_mu = PTHREAD_MUTEX_INITIALIZER;

static __attribute__((noinline)) dg_rd *rd_new(vkb_srv_tls *tl)
{
    dg_rd *r = NULL;
    while (posix_memalign((void **)&r, 64, sizeof(*r)))
        sched_yield(); /* no memory for 64 bytes: wait (never seen) */
    memset(r, 0, sizeof(*r));
    pthread_mutex_lock(&rd_mu);
    r->next = rd_head;
    __atomic_store_n(&rd_head, r, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&rd_mu);
    tl->dg_rd = r;
    return r;
}

static inline dg_rd *rd_enter(vkb_srv_tls *tl)
{
    dg_rd *r = tl->dg_rd;
    if (__builtin_expect(!r, 0)) r = rd_new(tl);
    __atomic_store_n(&r->seq, r->seq + 1, __ATOMIC_SEQ_CST);
    return r;
}

static inline void rd_exit(dg_rd *r)
{
    __atomic_store_n(&r->seq, r->seq + 1, __ATOMIC_RELEASE);
}

/* the grower, after raising `growing`: every thread inside a call has left it */
static void rd_wait(void)
{
    dg_rd *self = vkb_srv_tl.dg_rd;
    pthread_mutex_lock(&rd_mu);
    for (dg_rd *r = rd_head; r; r = r->next) {
        if (r == self) continue; /* never inside: grow() is called outside a mark */
        uint64_t v = __atomic_load_n(&r->seq, __ATOMIC_SEQ_CST);
        for (unsigned n = 0; (v & 1) && __atomic_load_n(&r->seq, __ATOMIC_ACQUIRE) == v; n++)
            if (n > 64) sched_yield();
    }
    pthread_mutex_unlock(&rd_mu);
}

/* ------------------------------------------------------------------ set table (reads without a lock) */

#define DG_TOMB 1ull

static dg_set *find(vkb_dgrow *g, VkDescriptorSet s)
{
    if (!s) return NULL;
    uint64_t key = (uint64_t)s;
    unsigned h = hk(key);
    for (unsigned i = 0; i < DG_SLOTS; i++) {
        unsigned k = (h + i) & (DG_SLOTS - 1);
        uint64_t v = __atomic_load_n(&g->slot[k].key, __ATOMIC_ACQUIRE);
        if (v == key) return __atomic_load_n(&g->slot[k].rec, __ATOMIC_ACQUIRE);
        if (!v) break;
    }
    if (__builtin_expect(!__atomic_load_n(&g->noverflow, __ATOMIC_ACQUIRE), 1)) return NULL;
    dg_set *r = NULL;
    pthread_mutex_lock(&g->lock);
    for (dg_set *e = g->all; e && !r; e = e->next)
        if (!e->in_table && e->id == s) r = e;
    pthread_mutex_unlock(&g->lock);
    return r;
}

/* under g->lock */
static int slot_insert(vkb_dgrow *g, dg_set *e)
{
    uint64_t key = (uint64_t)e->id;
    unsigned h = hk(key);
    for (unsigned i = 0; i < DG_SLOTS; i++) {
        unsigned k = (h + i) & (DG_SLOTS - 1);
        uint64_t v = g->slot[k].key;
        if (v == 0 || v == DG_TOMB) {
            __atomic_store_n(&g->slot[k].rec, e, __ATOMIC_RELAXED);
            __atomic_store_n(&g->slot[k].key, key, __ATOMIC_RELEASE);
            return 1;
        }
    }
    return 0;
}

static void slot_remove(vkb_dgrow *g, VkDescriptorSet s)
{
    uint64_t key = (uint64_t)s;
    unsigned h = hk(key);
    for (unsigned i = 0; i < DG_SLOTS; i++) {
        unsigned k = (h + i) & (DG_SLOTS - 1);
        uint64_t v = g->slot[k].key;
        if (v == key) {
            __atomic_store_n(&g->slot[k].key, DG_TOMB, __ATOMIC_RELEASE);
            /* tombs right before an empty slot end no probe: emptied, so misses stay short after many frees */
            if (!g->slot[(k + 1) & (DG_SLOTS - 1)].key)
                for (unsigned j = k; g->slot[j].key == DG_TOMB; j = (j - 1) & (DG_SLOTS - 1))
                    __atomic_store_n(&g->slot[j].key, 0, __ATOMIC_RELEASE);
            return;
        }
        if (!v) return;
    }
}

/* ------------------------------------------------------------------ layouts */

static dg_layout *find_layout(vkb_dgrow *g, VkDescriptorSetLayout l)
{
    for (dg_layout *r = g->layouts[hk((uint64_t)l) & (DG_LBUCKETS - 1)]; r; r = r->next)
        if (r->app == l) return r;
    return NULL;
}

static void unref_layout(vkb_dgrow *g, VkDevice device, dg_layout *r)
{
    if (--r->refs) return;
    if (r->own) g->destroy_dsl(device, r->own, NULL);
    free(r->b);
    free(r->bf);
    free(r);
}

static VkDescriptorSetLayout layout_handle(const dg_layout *r)
{
    return r->own ? r->own : r->app;
}

static VkResult VKAPI_CALL dg_CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *ci,
                                                        const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
    vkb_dgrow *g = cur();
    VkResult r = g->create_dsl(device, ci, a, out);
    if (r != VK_SUCCESS) return r;
    /* Kept: a variable-count binding of DG_BIG or more; binding flags the only extension; no immutable samplers. */
    const VkDescriptorSetLayoutBindingFlagsCreateInfo *fi = NULL;
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) return r;
        fi = (const void *)p;
    }
    if (!fi || fi->bindingCount != ci->bindingCount) return r;
    int var = -1;
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        if (ci->pBindings[i].pImmutableSamplers) return r;
        if (ci->pBindings[i].descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) return r;
        if (fi->pBindingFlags[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT) var = (int)i;
    }
    if (var < 0 || ci->pBindings[var].descriptorCount < DG_BIG) return r;
    dg_layout *L = calloc(1, sizeof(*L));
    if (L) {
        L->b = malloc(ci->bindingCount * sizeof(*L->b));
        L->bf = malloc(ci->bindingCount * sizeof(*L->bf));
    }
    if (!L || !L->b || !L->bf) {
        if (L) free(L->b), free(L->bf);
        free(L);
        return r;
    }
    memcpy(L->b, ci->pBindings, ci->bindingCount * sizeof(*L->b));
    memcpy(L->bf, fi->pBindingFlags, ci->bindingCount * sizeof(*L->bf));
    L->app = *out;
    L->alive = 1;
    L->refs = 1;
    L->flags = ci->flags;
    L->n = ci->bindingCount;
    L->var = var;
    pthread_mutex_lock(&g->lock);
    if (g->sv_on) {
        L->sv = sv_get(g, layout_sig(ci, fi->pBindingFlags));
        if (L->sv) L->sv->type = (uint32_t)ci->pBindings[var].descriptorType;
    }
    unsigned h = hk((uint64_t)*out) & (DG_LBUCKETS - 1);
    L->next = g->layouts[h];
    g->layouts[h] = L;
    pthread_mutex_unlock(&g->lock);
    return r;
}

/* Our own copy of a kept layout, for the sets made from it after the app destroys its own (growth allocates). */
static VkDescriptorSetLayout make_own(vkb_dgrow *g, VkDevice device, const dg_layout *L)
{
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, L->n, L->bf};
    VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &fi, L->flags, L->n, L->b};
    VkDescriptorSetLayout l = VK_NULL_HANDLE;
    if (g->create_dsl(device, &ci, NULL, &l) != VK_SUCCESS) return VK_NULL_HANDLE;
    return l;
}

static void VKAPI_CALL dg_DestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout l, const VkAllocationCallbacks *a)
{
    vkb_dgrow *g = cur();
    if (l) {
        pthread_mutex_lock(&g->lock);
        for (dg_layout **rp = &g->layouts[hk((uint64_t)l) & (DG_LBUCKETS - 1)]; *rp; rp = &(*rp)->next) {
            if ((*rp)->app != l) continue;
            dg_layout *L = *rp;
            *rp = L->next;
            L->alive = 0;
            if (L->refs > 1 && !L->own) L->own = make_own(g, device, L); /* sets remain that may grow */
            unref_layout(g, device, L);
            break;
        }
        pthread_mutex_unlock(&g->lock);
    }
    g->destroy_dsl(device, l, a);
}

static VkResult VKAPI_CALL dg_CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a,
                                                   VkPipelineLayout *out)
{
    vkb_dgrow *g = cur();
    pthread_mutex_lock(&g->lock);
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) {
        dg_layout *L = ci->pSetLayouts[i] ? find_layout(g, ci->pSetLayouts[i]) : NULL;
        if (L) L->in_pl = 1;
    }
    pthread_mutex_unlock(&g->lock);
    return g->create_pl(device, ci, a, out);
}

/* ------------------------------------------------------------------ growth */

static int is_null(VkDescriptorType t, const VkWriteDescriptorSet *w, uint32_t k)
{
    switch ((int)t) {
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: return w->pImageInfo && !w->pImageInfo[k].imageView;
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: return w->pTexelBufferView && !w->pTexelBufferView[k];
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: return w->pBufferInfo && !w->pBufferInfo[k].buffer;
    default: return 0;
    }
}

static int nullable(VkDescriptorType t)
{
    VkWriteDescriptorSet w = {0};
    w.pImageInfo = (const VkDescriptorImageInfo[1]){{0}};
    w.pTexelBufferView = (const VkBufferView[1]){0};
    w.pBufferInfo = (const VkDescriptorBufferInfo[1]){{0}};
    return is_null(t, &w, 0);
}

/* Null writes over [from, to) of the variable binding of set `real` (as the app's zero-fill did), in chunks. */
static void write_nulls(vkb_dgrow *g, VkDevice device, const dg_layout *L, VkDescriptorSet real, uint32_t from, uint32_t to)
{
    VkDescriptorType t = L->b[L->var].descriptorType;
    if (from >= to || !nullable(t)) return;
    uint32_t chunk = to - from < DG_NULL_CHUNK ? to - from : DG_NULL_CHUNK;
    VkDescriptorImageInfo *ii = NULL;
    VkDescriptorBufferInfo *bi = NULL;
    VkBufferView *tv = NULL;
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, real, L->b[L->var].binding, 0, 0, t, NULL, NULL, NULL};
    if (t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)
        w.pImageInfo = ii = calloc(chunk, sizeof(*ii));
    else if (t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
        w.pTexelBufferView = tv = calloc(chunk, sizeof(*tv));
    else {
        w.pBufferInfo = bi = calloc(chunk, sizeof(*bi));
        if (bi)
            for (uint32_t i = 0; i < chunk; i++) bi[i].range = VK_WHOLE_SIZE;
    }
    if (ii || tv || bi)
        for (uint32_t e = from; e < to; e += chunk) {
            w.dstArrayElement = e;
            w.descriptorCount = to - e < chunk ? to - e : chunk;
            g->update(device, 1, &w, 0, NULL);
        }
    free(ii);
    free(tv);
    free(bi);
}

/* Grows set e to at least `need` (whole when need == asked) under its write lock. 0 on success. */
/* Called outside a reader mark. */
static int grow(vkb_dgrow *g, VkDevice device, dg_set *e, uint32_t need, const char *why)
{
    pthread_mutex_lock(&e->mu);
    if (e->cap >= need) {
        pthread_mutex_unlock(&e->mu);
        return 0;
    }
    __atomic_store_n(&e->growing, 1, __ATOMIC_SEQ_CST);
    rd_wait(); /* no call is using e->real / e->cap from here until growing is lowered */
    double t0 = now_ms();
    uint32_t nc = e->cap;
    while (nc < need) nc = nc > e->asked / 2 ? e->asked : nc * 2;
    if (nc < need || nc > e->asked) nc = e->asked;
    const dg_layout *L = e->L;
    VkDescriptorPoolSize ps[64];
    uint32_t nps = 0;
    for (uint32_t i = 0; i < L->n && nps < 64; i++) {
        uint32_t c = (int)i == L->var ? nc : L->b[i].descriptorCount;
        if (!c) continue;
        uint32_t k = 0;
        while (k < nps && ps[k].type != L->b[i].descriptorType) k++;
        if (k == nps) ps[nps++] = (VkDescriptorPoolSize){L->b[i].descriptorType, 0};
        ps[k].descriptorCount += c;
    }
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
                                      (L->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT)
                                          ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0,
                                      1, nps, ps};
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetLayout lh = layout_handle(L);
    VkDescriptorSetVariableDescriptorCountAllocateInfo vi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO, NULL, 1, &nc};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, &vi, VK_NULL_HANDLE, 1, &lh};
    VkResult r = lh ? g->create_pool(device, &pci, NULL, &pool) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS) {
        ai.descriptorPool = pool;
        r = g->allocate(device, &ai, &set);
    }
    if (r != VK_SUCCESS) {
        if (pool) g->destroy_pool(device, pool, NULL);
        __atomic_store_n(&e->growing, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&e->mu);
        __atomic_add_fetch(&g->failed, 1, __ATOMIC_RELAXED);
        VKB_WARN("descriptor set %llx could not grow from %u to %u descriptors (%d, %s): writes past %u are left out (VKBRIDGE_DESC_GROW)",
                 (unsigned long long)(uint64_t)e->id, e->cap, nc, r, why, e->cap);
        return -1;
    }
    /* The old contents: every binding whole, the variable one up to the old size. */
    VkCopyDescriptorSet cp[64];
    uint32_t ncp = 0;
    for (uint32_t i = 0; i < L->n && ncp < 64; i++) {
        uint32_t c = (int)i == L->var ? e->cap : L->b[i].descriptorCount;
        if (c) cp[ncp++] = (VkCopyDescriptorSet){VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, e->real, L->b[i].binding, 0, set, L->b[i].binding, 0, c};
    }
    if (ncp) g->update(device, 0, NULL, ncp, cp);
    if (e->init_null) write_nulls(g, device, L, set, e->cap, nc);
    uint32_t old = e->cap;
    if (e->own_pool) g->destroy_pool(device, e->own_pool, NULL);
    e->own_pool = pool;
    e->real = set;
    e->cap = nc;
    __atomic_add_fetch(&g->held_sum, (uint64_t)(nc - old), __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->grown, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&e->full, nc == e->asked, __ATOMIC_RELEASE);
    __atomic_store_n(&e->growing, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&e->mu);
    if (__atomic_fetch_add(&told_lines, 1, __ATOMIC_RELAXED) < DG_LINES)
        VKB_INFO("descriptor set %llx grown from %u to %u descriptors of %u (%s) in %.1f ms; device %u's grown-on-demand sets hold %llu of the "
                 "%llu descriptors asked (VKBRIDGE_DESC_GROW)", (unsigned long long)(uint64_t)e->id, old, nc, e->asked, why, now_ms() - t0,
                 g->dev_id, (unsigned long long)__atomic_load_n(&g->held_sum, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g->asked_sum, __ATOMIC_RELAXED));
    return 0;
}

/* ------------------------------------------------------------------ VKBRIDGE_SV_SIZE=1: shader-visible heap sets watched (learn and log only) */

/* bits of a reach (the power of two it passed) */
static inline uint32_t sv_bits(uint32_t r)
{
    return r > 1 ? 32 - __builtin_clz(r - 1) : r;
}

/* what sizing a signature's sets by its reach would make them: max(65536, 1.5 x reach + 32768, rounded up to 16384), at most asked
 */
static uint32_t sv_size(uint32_t reach, uint32_t asked)
{
    uint64_t c = ((uint64_t)reach * 3 / 2 + 32768 + 16383) / 16384 * 16384;
    if (c < DG_BIG) c = DG_BIG;
    return c < asked ? (uint32_t)c : asked;
}

/* under g->lock: a signature's reach this session (its live sets and those freed) */
static uint32_t sv_reach(vkb_dgrow *g, const dg_sv *v)
{
    uint32_t r = v->reach_dead;
    for (dg_set *e = g->all; e; e = e->next)
        if (e->watch && e->sv == v) {
            uint32_t x = __atomic_load_n(&e->reach, __ATOMIC_RELAXED);
            if (x > r) r = x;
        }
    return r;
}

/* under g->lock: the line of one signature (what: why it is printed now) */
static void sv_line(vkb_dgrow *g, dg_sv *v, const char *what)
{
    if (!v->made) return;
    uint32_t r = sv_reach(g, v), learn = r > v->f_reach ? r : v->f_reach;
    uint32_t c = sv_size(learn, v->asked);
    double y = (double)v->made_asked * DG_SV_MB_PER_M / 1e6, x = (double)v->made * c * DG_SV_MB_PER_M / 1e6;
    if (x > y) x = y;
    char fb[48], fl[64] = "", tm[48] = "";
    if (v->first_bind >= 0) snprintf(fb, sizeof(fb), ", first bind +%.1f s", v->first_bind / 1e3);
    else fb[0] = 0;
    if (v->f_reach) snprintf(fl, sizeof(fl), ", learned before %u", v->f_reach);
    uint32_t nt = __atomic_load_n(&v->tmpl, __ATOMIC_RELAXED);
    if (nt) snprintf(tm, sizeof(tm), ", %u template updates not seen", nt);
    v->l_reach = r;
    v->l_made = v->made;
    v->l_bound = v->nbound;
    if (g->sv_lines++ >= DG_SV_LINES) return;
    VKB_INFO("visible heap sets (VKBRIDGE_SV_SIZE): layout %016llx type %u: %u sets (%u bound%s), reach %u of %u; sized they would hold %.0f of %.0f MB "
             "(%u descriptors a set%s%s; device %u, %s)", (unsigned long long)v->sig, v->type, v->made, v->nbound, fb, r, v->asked, x, y, c, fl, tm,
             g->dev_id, what);
}

/* under g->lock: every signature's line (changed only: those that changed since their last line) and, at the end, the total */
static void sv_table(vkb_dgrow *g, int changed_only, const char *what)
{
    double x = 0, y = 0;
    uint32_t sets = 0, bound = 0, lays = 0;
    for (uint32_t i = 0; i < g->nsv; i++) {
        dg_sv *v = &g->sv[i];
        if (!v->made) continue;
        uint32_t r = sv_reach(g, v);
        if (!changed_only || r != v->l_reach || v->made != v->l_made || v->nbound != v->l_bound) sv_line(g, v, what);
        uint32_t learn = r > v->f_reach ? r : v->f_reach, c = sv_size(learn, v->asked);
        double yi = (double)v->made_asked * DG_SV_MB_PER_M / 1e6, xi = (double)v->made * c * DG_SV_MB_PER_M / 1e6;
        y += yi;
        x += xi < yi ? xi : yi;
        sets += v->made;
        bound += v->nbound;
        lays++;
    }
    if (!changed_only && lays)
        VKB_INFO("visible heap sets (VKBRIDGE_SV_SIZE): device %u: %u sets of %u layouts, %u bound%s; sized by their reach they would hold %.0f of %.0f MB "
                 "(the Mali driver's pages at ~%.0f MB a million descriptors); nothing resized (learn and log only); %s", g->dev_id, sets, lays, bound,
                 g->sv_over ? " (more were not watched: table share full)" : "", x, y, DG_SV_MB_PER_M, what);
}

typedef struct {
    uint64_t sig;
    uint32_t asked, reach, bound, nord;
    uint64_t ord;
} sv_frow;

/* the file's rows into r[DG_SV_SIGS]; their count, or -1 (no file / not ours) */
static int sv_read(const char *path, sv_frow *r, uint32_t *lng, uint32_t *fired)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[200];
    int n = 0, ok = 0;
    *lng = *fired = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long long sig;
        unsigned a, b, c;
        if (!ok) {
            if (strncmp(line, "v1", 2)) break;
            ok = 1;
        } else if (sscanf(line, "long %u fired %u", &a, &b) == 2) {
            *lng = a;
            *fired = b;
        } else if (sscanf(line, "L %llx asked %u reach %u bound %u", &sig, &a, &b, &c) == 4) {
            int k = 0;
            while (k < n && r[k].sig != sig) k++;
            if (k == n) {
                if (n >= DG_SV_SIGS) continue;
                memset(&r[n++], 0, sizeof(*r));
                r[k].sig = sig;
            }
            r[k].asked = a;
            r[k].reach = b;
            r[k].bound = c;
        } else if (sscanf(line, "H %llx %u bound %u", &sig, &a, &b) == 3 && a < DG_SV_ORDS) {
            for (int k = 0; k < n; k++)
                if (r[k].sig == sig) {
                    if (b) r[k].ord |= 1ull << a;
                    if (a + 1 > r[k].nord) r[k].nord = a + 1;
                }
        }
    }
    fclose(f);
    return ok ? n : -1;
}

/* under g->lock: the session merged into the file as it is now (the reach and bound only grow; ordinals bound in any session
 * stay bound; one more long session once this device has lived long_ms past its first bind) - tmp + rename */
static void sv_save(vkb_dgrow *g)
{
    if (!g->sv_file[0]) return;
    int any = 0;
    for (uint32_t i = 0; i < g->nsv; i++) any |= g->sv[i].made != 0;
    if (!any) return;
    sv_frow r[DG_SV_SIGS];
    uint32_t lng = 0, fired = 0;
    int n = sv_read(g->sv_file, r, &lng, &fired);
    if (n < 0) n = 0;
    for (uint32_t i = 0; i < g->nsv; i++) {
        dg_sv *v = &g->sv[i];
        if (!v->made) continue;
        int k = 0;
        while (k < n && r[k].sig != v->sig) k++;
        if (k == n) {
            if (n >= DG_SV_SIGS) continue;
            memset(&r[n++], 0, sizeof(*r));
            r[k].sig = v->sig;
        }
        uint32_t re = sv_reach(g, v);
        if (v->asked > r[k].asked) r[k].asked = v->asked;
        if (re > r[k].reach) r[k].reach = re;
        if (v->nbound > r[k].bound) r[k].bound = v->nbound;
        r[k].ord |= v->ord_bound;
        uint32_t no = v->made < DG_SV_ORDS ? v->made : DG_SV_ORDS;
        if (no > r[k].nord) r[k].nord = no;
    }
    int is_long = g->first_bind >= 0 && now_ms() - g->t0 - g->first_bind >= g->long_ms;
    int add = is_long && !g->long_counted;
    char tmp[540];
    snprintf(tmp, sizeof(tmp), "%s.tmp%d", g->sv_file, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "v1\nlong %u fired %u\n", lng + add, fired);
    for (int k = 0; k < n; k++) fprintf(f, "L %016llx asked %u reach %u bound %u\n", (unsigned long long)r[k].sig, r[k].asked, r[k].reach, r[k].bound);
    for (int k = 0; k < n; k++)
        for (uint32_t o = 0; o < r[k].nord; o++) fprintf(f, "H %016llx %u bound %d\n", (unsigned long long)r[k].sig, o, (int)((r[k].ord >> o) & 1));
    if (fclose(f) == 0 && rename(tmp, g->sv_file) == 0) {
        if (add) g->long_counted = 1;
        g->dirty = 0;
        g->last_save = now_ms();
    } else unlink(tmp);
}

/* a watched set's reach rose to end (CAS; the line and the file when a power of two from 16384 is passed for its signature) */
static __attribute__((noinline)) void sv_raise(vkb_dgrow *g, dg_set *e, uint32_t end)
{
    if (end > e->asked) end = e->asked;
    uint32_t old = __atomic_load_n(&e->reach, __ATOMIC_RELAXED);
    while (end > old && !__atomic_compare_exchange_n(&e->reach, &old, end, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (end <= old || end < DG_START) return;
    uint32_t b = sv_bits(end), p = __atomic_load_n(&e->sv->p2, __ATOMIC_RELAXED);
    while (b > p && !__atomic_compare_exchange_n(&e->sv->p2, &p, b, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (b <= p) return;
    pthread_mutex_lock(&g->lock);
    sv_line(g, e->sv, "its reach passed a power of two");
    g->dirty = 1; /* saved by the tick (5 s) or at the end */
    pthread_mutex_unlock(&g->lock);
}

/* outside any reader mark: a write / copy into element [first, first + count) of a watched set's binding */
static inline void sv_note(vkb_dgrow *g, dg_set *e, uint32_t binding, uint32_t first, uint32_t count)
{
    /* vkd3d's heap zero-fill (one write from 0 over the whole binding) is no reach of the game's (server_emu_desc.c does the same) */
    if (binding != e->vbind || (first == 0 && count >= DG_BIG)) return;
    if (first + count > __atomic_load_n(&e->reach, __ATOMIC_RELAXED)) sv_raise(g, e, first + count);
}

/* every write / copy of a call into watched sets */
static __attribute__((noinline)) void sv_note_all(vkb_dgrow *g, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *cp)
{
    VkDescriptorSet lh = VK_NULL_HANDLE;
    dg_set *le = NULL; /* a handle the call repeats (vkd3d's copies into one heap) looked up once */
    for (uint32_t i = 0; i < nw; i++) {
        dg_set *e = w[i].dstSet == lh ? le : (lh = w[i].dstSet, le = find(g, lh));
        if (e && e->watch) sv_note(g, e, w[i].dstBinding, w[i].dstArrayElement, w[i].descriptorCount);
    }
    for (uint32_t i = 0; i < nc; i++) {
        dg_set *e = cp[i].dstSet == lh ? le : (lh = cp[i].dstSet, le = find(g, lh));
        if (e && e->watch) sv_note(g, e, cp[i].dstBinding, cp[i].dstArrayElement, cp[i].descriptorCount);
    }
}

/* a watched set's first bind */
static __attribute__((noinline)) void sv_bound(vkb_dgrow *g, dg_set *e)
{
    double t = now_ms() - g->t0;
    pthread_mutex_lock(&g->lock);
    dg_sv *v = e->sv;
    v->nbound++;
    if (e->ord < DG_SV_ORDS) v->ord_bound |= 1ull << e->ord;
    if (v->first_bind < 0) v->first_bind = t;
    if (g->first_bind < 0) g->first_bind = t;
    g->dirty = 1;
    pthread_mutex_unlock(&g->lock);
}

/* the devices' table walked by one thread every 5 s (lines every 30 s when changed, the file when due); a device's end takes sv_mu */
static pthread_mutex_t sv_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t sv_once = PTHREAD_ONCE_INIT;

static void *sv_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts = {5, 0};
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&sv_mu);
        for (unsigned i = 0; i < 4096; i++) {
            vkb_dgrow *g = states[i];
            if (!g || !g->sv_on) continue;
            double now = now_ms();
            pthread_mutex_lock(&g->lock);
            if (now - g->last_log >= 30000) {
                sv_table(g, 1, "every 30 s, changed");
                g->last_log = now;
            }
            int lng = g->first_bind >= 0 && now - g->t0 - g->first_bind >= g->long_ms;
            if (g->dirty || (lng && !g->long_counted) || now - g->last_save >= 60000) sv_save(g);
            pthread_mutex_unlock(&g->lock);
        }
        pthread_mutex_unlock(&sv_mu);
    }
    return NULL;
}

static void sv_start(void)
{
    pthread_t th;
    if (pthread_create(&th, NULL, sv_thread, NULL) == 0) pthread_detach(th);
}

/* VKBRIDGE_SV_SIZE=1 on device g: the file named and read, the line */
static void sv_init(vkb_dgrow *g, vkb_srv_table *t)
{
    g->sv = calloc(DG_SV_SIGS, sizeof(*g->sv));
    if (!g->sv) return;
    g->t0 = g->last_log = g->last_save = now_ms();
    g->first_bind = -1;
    const char *ls = vkb_srv_env("VKBRIDGE_SV_SIZE_LONG_S");
    g->long_ms = (ls && *ls ? atof(ls) : 300.0) * 1e3;
    const char *dir = vkb_pcache_dir();
    if (dir && *dir && t->proc && t->proc->comm[0]) {
        char prog[40];
        snprintf(prog, sizeof(prog), "%s", t->proc->comm);
        for (char *c = prog; *c; c++)
            if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '.')) *c = '_';
        if (prog[0] == '.') prog[0] = '_';
        snprintf(g->sv_file, sizeof(g->sv_file), "%s/svsize-%s.txt", dir, prog);
    }
    sv_frow r[DG_SV_SIGS];
    int n = g->sv_file[0] ? sv_read(g->sv_file, r, &g->f_long, &g->f_fired) : -1;
    g->f_found = n >= 0;
    for (int k = 0; k < n; k++) {
        dg_sv *v = sv_get(g, r[k].sig);
        if (!v) break;
        v->asked = r[k].asked;
        v->f_reach = r[k].reach;
        v->f_bound = r[k].bound;
    }
    char why[160];
    if (!g->sv_file[0]) snprintf(why, sizeof(why), "no file (no cache dir or program name)");
    else if (!g->f_found) snprintf(why, sizeof(why), "no svsize file yet");
    else
        snprintf(why, sizeof(why), "%u long session%s (2 needed before sizes could be used), fired %u, %d layouts", g->f_long, g->f_long == 1 ? "" : "s",
                 g->f_fired, n);
    VKB_INFO("device %u: VKBRIDGE_SV_SIZE=1: learn and log only, every set made as the app asks; sets of %u+ variable descriptors a pipeline layout "
             "names are watched (reach, binds) into %s: %s; a session counts as long %.0f s after its first bind", t->id, DG_BIG,
             g->sv_file[0] ? g->sv_file : "nothing", why, g->long_ms / 1e3);
    pthread_once(&sv_once, sv_start);
    g->sv_on = 1;
}

/* ------------------------------------------------------------------ allocation and freeing */

static void drop_rec(vkb_dgrow *g, VkDevice device, dg_set *e)
{
    /* under g->lock; e already unlinked from g->all */
    if (e->in_table) slot_remove(g, e->id);
    else __atomic_sub_fetch(&g->noverflow, 1, __ATOMIC_RELEASE);
    if (e->own_pool) g->destroy_pool(device, e->own_pool, NULL);
    if (e->watch) { /* its reach stays in its signature's record */
        uint32_t r = __atomic_load_n(&e->reach, __ATOMIC_RELAXED);
        if (r > e->sv->reach_dead) e->sv->reach_dead = r;
        g->nwatch--;
    } else {
        g->asked_sum -= e->asked;
        g->held_sum -= e->cap;
    }
    unref_layout(g, device, e->L);
    pthread_mutex_destroy(&e->mu);
    free(e);
    g->nlive--;
    __atomic_sub_fetch(&g->nset, 1, __ATOMIC_RELEASE);
}

static VkResult VKAPI_CALL dg_AllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *out)
{
    vkb_dgrow *g = cur();
    uint32_t n = ai->descriptorSetCount;
    VkDescriptorSetVariableDescriptorCountAllocateInfo *vc = NULL;
    for (const VkBaseInStructure *p = ai->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO) vc = (void *)p;
    if (!vc || vc->descriptorSetCount != n || n > 64) return g->allocate(device, ai, out);
    dg_layout *Ls[64];
    uint32_t cnt[64];
    unsigned char wat[64];
    int any = 0;
    pthread_mutex_lock(&g->lock);
    for (uint32_t i = 0; i < n; i++) {
        cnt[i] = vc->pDescriptorCounts[i];
        wat[i] = 0;
        Ls[i] = find_layout(g, ai->pSetLayouts[i]);
        if (!Ls[i] || cnt[i] < DG_BIG) {
            Ls[i] = NULL;
            continue;
        }
        if (Ls[i]->in_pl) { /* named in a pipeline layout already: it will be bound, made whole */
            g->full_from_start++;
            if (g->sv_on && Ls[i]->sv && g->nwatch < DG_SV_MAX) { /* VKBRIDGE_SV_SIZE: made as asked, watched */
                g->nwatch++;
                g->nlive++;
                Ls[i]->refs++;
                wat[i] = 1;
                any = 1;
                continue;
            }
            if (g->sv_on) g->sv_over++;
            Ls[i] = NULL;
            continue;
        }
        if (g->nlive - g->nwatch >= DG_SLOTS / 2) { /* the table keeps half its slots free (short misses; never full): made whole */
            if (!g->table_full++)
                VKB_INFO("device %u: %u descriptor sets are grown on demand already; more are made whole (VKBRIDGE_DESC_GROW)", g->dev_id, g->nlive);
            Ls[i] = NULL;
            continue;
        }
        g->nlive++; /* reserved: the record takes it over, or it is given back */
        cnt[i] = DG_START;
        Ls[i]->refs++; /* held across the call */
        any = 1;
    }
    pthread_mutex_unlock(&g->lock);
    if (!any) return g->allocate(device, ai, out);
    const uint32_t *orig = vc->pDescriptorCounts;
    vc->pDescriptorCounts = cnt;
    VkResult r = g->allocate(device, ai, out);
    vc->pDescriptorCounts = orig;
    pthread_mutex_lock(&g->lock);
    for (uint32_t i = 0; i < n; i++) {
        if (!Ls[i]) continue;
        dg_set *e = NULL;
        if (r == VK_SUCCESS && posix_memalign((void **)&e, 64, sizeof(*e))) e = NULL;
        if (e && wat[i]) { /* VKBRIDGE_SV_SIZE: whole, never grown; not in the grown-on-demand totals */
            *e = (dg_set){.id = out[i], .app_pool = ai->descriptorPool, .L = Ls[i], .asked = orig[i], .vbind = Ls[i]->b[Ls[i]->var].binding,
                            .cap = orig[i], .real = out[i], .full = 1, .watch = 1, .sv = Ls[i]->sv};
            pthread_mutex_init(&e->mu, NULL);
            dg_sv *v = e->sv;
            e->ord = v->made++;
            v->made_asked += e->asked;
            if (e->asked > v->asked) v->asked = e->asked;
            g->dirty = 1;
            e->in_table = slot_insert(g, e);
            if (!e->in_table && !__atomic_fetch_add(&g->noverflow, 1, __ATOMIC_RELEASE))
                VKB_INFO("device %u: descriptor set table has no slot for a set; it is found by a list from now on (VKBRIDGE_DESC_GROW)", g->dev_id);
            e->next = g->all;
            g->all = e;
            __atomic_add_fetch(&g->nset, 1, __ATOMIC_RELEASE);
            continue;
        }
        if (e) {
            *e = (dg_set){.id = out[i], .app_pool = ai->descriptorPool, .L = Ls[i], .asked = orig[i], .vbind = Ls[i]->b[Ls[i]->var].binding,
                            .cap = DG_START, .real = out[i]};
            pthread_mutex_init(&e->mu, NULL);
            e->in_table = slot_insert(g, e);
            if (!e->in_table && !__atomic_fetch_add(&g->noverflow, 1, __ATOMIC_RELEASE))
                VKB_INFO("device %u: descriptor set table has no slot for a set; it is found by a list from now on (VKBRIDGE_DESC_GROW)", g->dev_id);
            e->next = g->all;
            g->all = e;
            g->asked_sum += e->asked;
            g->held_sum += e->cap;
            g->made++;
            __atomic_add_fetch(&g->nset, 1, __ATOMIC_RELEASE);
            if (!g->told++)
                VKB_INFO("device %u: descriptor sets of %u+ variable descriptors no pipeline layout names yet are made with %u and grown "
                         "as they are written (VKBRIDGE_DESC_GROW): first one asked %u (layout %#llx)", g->dev_id, DG_BIG, DG_START, e->asked,
                         (unsigned long long)(uint64_t)ai->pSetLayouts[i]);
            continue; /* the record keeps the layout ref and the reservation */
        }
        free(e);
        g->nlive--;
        if (wat[i]) g->nwatch--;
        unref_layout(g, device, Ls[i]);
    }
    pthread_mutex_unlock(&g->lock);
    return r;
}

static void forget_pool(vkb_dgrow *g, VkDevice device, VkDescriptorPool pool)
{
    if (!__atomic_load_n(&g->nset, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g->lock);
    for (dg_set **ep = &g->all; *ep;) {
        if ((*ep)->app_pool == pool) {
            dg_set *e = *ep;
            *ep = e->next;
            drop_rec(g, device, e);
        } else ep = &(*ep)->next;
    }
    pthread_mutex_unlock(&g->lock);
}

static VkResult VKAPI_CALL dg_FreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t n, const VkDescriptorSet *sets)
{
    vkb_dgrow *g = cur();
    if (__atomic_load_n(&g->nset, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g->lock);
        for (uint32_t i = 0; i < n; i++) {
            if (!sets[i] || !find(g, sets[i])) continue;
            for (dg_set **ep = &g->all; *ep; ep = &(*ep)->next)
                if ((*ep)->id == sets[i]) {
                    dg_set *e = *ep;
                    *ep = e->next;
                    drop_rec(g, device, e);
                    break;
                }
        }
        pthread_mutex_unlock(&g->lock);
    }
    return g->free_sets(device, pool, n, sets);
}

static VKAPI_ATTR VkResult VKAPI_CALL dg_ResetDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
{
    vkb_dgrow *g = cur();
    forget_pool(g, device, pool);
    return g->reset_pool(device, pool, flags);
}

static VKAPI_ATTR void VKAPI_CALL dg_DestroyDescriptorPool(VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks *a)
{
    vkb_dgrow *g = cur();
    if (pool) forget_pool(g, device, pool);
    g->destroy_pool(device, pool, a);
}

/* ------------------------------------------------------------------ updates */

#define DG_RES 64 /* writes / copies handled in one piece; bigger calls are split (writes first, then copies: Vulkan's order) */

/* Where a write to the variable binding ends once trailing nulls past cap are left out (they are null already, or
 * will be written null when the set grows): the need. *trim = the count kept (0 = nothing left to write). */
static uint32_t write_need(const dg_set *e, const VkWriteDescriptorSet *w, uint32_t *trim, int *nulltail)
{
    uint32_t end = w->dstArrayElement + w->descriptorCount;
    *trim = w->descriptorCount;
    *nulltail = 0;
    if (end <= e->cap) return end;
    VkDescriptorType t = e->L->b[e->L->var].descriptorType;
    if (w->descriptorType != t) return end;
    uint32_t first_past = w->dstArrayElement >= e->cap ? 0 : e->cap - w->dstArrayElement;
    uint32_t k = w->descriptorCount;
    while (k > first_past && is_null(t, w, k - 1)) k--;
    if (k > first_past) return w->dstArrayElement + k; /* a real descriptor past cap: grow to it (its own trailing nulls too) */
    *trim = first_past;
    *nulltail = 1;
    return 0;
}

static inline uint32_t var_binding(const dg_set *e)
{
    return e->vbind;
}

/* inside a mark (or for a full set): the element range reaches past the set's size */
static inline int past(const dg_set *e, uint32_t binding, uint32_t first, uint32_t count)
{
    return e && binding == var_binding(e) && first + count > e->cap;
}

static inline int moved(const dg_set *e)
{
    return e && e->real != e->id;
}

/* Inside the caller's mark: a call that reaches nothing past a size but names grown sets (vkd3d's copies from a CPU heap that grew,
 * a shader-visible heap grown whole at its bind) - the same call with the grown sets' handles. */
static __attribute__((noinline)) void update_moved(vkb_dgrow *g, VkDevice device, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                   const VkCopyDescriptorSet *cp)
{
    VkWriteDescriptorSet w2[DG_RES];
    VkCopyDescriptorSet c2[DG_RES];
    VkDescriptorSet lh = VK_NULL_HANDLE;
    dg_set *le = NULL;
#define REAL(h) ((h) == lh ? (le ? le->real : (h)) : (lh = (h), le = find(g, (h)), le ? le->real : (h)))
    for (uint32_t i = 0; i < nw; i++) {
        w2[i] = w[i];
        w2[i].dstSet = REAL(w[i].dstSet);
    }
    for (uint32_t i = 0; i < nc; i++) {
        c2[i] = cp[i];
        c2[i].dstSet = REAL(cp[i].dstSet);
        c2[i].srcSet = REAL(cp[i].srcSet);
    }
#undef REAL
    g->update(device, nw, w2, nc, c2);
}

/* the sets a call needs grown (distinct, each with its largest need) */
typedef struct {
    dg_set *s[DG_RES * 3]; /* a write's set, a copy's two */
    uint32_t need[DG_RES * 3];
    uint32_t n;
} dg_grow_list;

static void need_add(dg_grow_list *l, dg_set *e, uint32_t need)
{
    if (need > e->asked) need = e->asked; /* a reach past the app's own count is passed on as it is */
    if (need <= e->cap) return;
    for (uint32_t i = 0; i < l->n; i++)
        if (l->s[i] == e) {
            if (need > l->need[i]) l->need[i] = need;
            return;
        }
    l->s[l->n] = e;
    l->need[l->n++] = need;
}

/* Inside a reader mark (or none when every set is full) with no set growing: who is growing now, if anyone (the mark then left
 * and the growth waited for). Returns the mark. */
static inline dg_rd *mark(vkb_srv_tls *tl, uint32_t nw, dg_set *const *rw, uint32_t nc, dg_set *const *rd_, dg_set *const *rs)
{
    for (;;) {
        dg_rd *me = rd_enter(tl);
        dg_set *busy = NULL;
        for (uint32_t i = 0; i < nw && !busy; i++)
            if (rw[i] && __atomic_load_n(&rw[i]->growing, __ATOMIC_SEQ_CST)) busy = rw[i];
        for (uint32_t i = 0; i < nc && !busy; i++) {
            if (rd_[i] && __atomic_load_n(&rd_[i]->growing, __ATOMIC_SEQ_CST)) busy = rd_[i];
            else if (rs[i] && __atomic_load_n(&rs[i]->growing, __ATOMIC_SEQ_CST)) busy = rs[i];
        }
        if (!busy) return me;
        rd_exit(me);
        pthread_mutex_lock(&busy->mu); /* the growth holds it */
        pthread_mutex_unlock(&busy->mu);
    }
}

/* A call that moves handles, reaches past a size or needs a growth (rare: a growth, vkd3d's zero-fill, a grown set). */
static __attribute__((noinline)) void update_slow(vkb_dgrow *g, vkb_srv_tls *tl, VkDevice device, uint32_t nw, const VkWriteDescriptorSet *w,
                                                  uint32_t nc, const VkCopyDescriptorSet *cp)
{
    dg_set *rw[DG_RES], *rd_[DG_RES], *rs[DG_RES];
    int open = 0;
    for (uint32_t i = 0; i < nw; i++) {
        dg_set *e = rw[i] = find(g, w[i].dstSet);
        if (e) open |= !__atomic_load_n(&e->full, __ATOMIC_ACQUIRE);
    }
    for (uint32_t i = 0; i < nc; i++) {
        dg_set *e = rd_[i] = find(g, cp[i].dstSet), *f = rs[i] = find(g, cp[i].srcSet);
        if (e) open |= !__atomic_load_n(&e->full, __ATOMIC_ACQUIRE);
        if (f) open |= !__atomic_load_n(&f->full, __ATOMIC_ACQUIRE);
    }
    dg_rd *me = NULL;
    int tries = 0, nomore = 0;
again:
    if (open) me = mark(tl, nw, rw, nc, rd_, rs);
    /* inside the mark: real and cap stay as read. Needs; whether anything was moved or reaches past a size */
    dg_grow_list gl;
    gl.n = 0;
    int tx = 0;
    for (uint32_t i = 0; i < nw; i++) {
        dg_set *e = rw[i];
        if (!e) continue;
        tx |= e->real != e->id;
        if (w[i].dstBinding != var_binding(e) || w[i].dstArrayElement + w[i].descriptorCount <= e->cap) continue;
        tx = 1;
        uint32_t trim;
        int nt;
        uint32_t need = write_need(e, &w[i], &trim, &nt);
        if (!nomore) need_add(&gl, e, need);
    }
    for (uint32_t i = 0; i < nc; i++) {
        dg_set *e = rd_[i], *f = rs[i];
        uint32_t end;
        if (e) {
            tx |= e->real != e->id;
            if (cp[i].dstBinding == var_binding(e) && (end = cp[i].dstArrayElement + cp[i].descriptorCount) > e->cap) {
                tx = 1;
                if (!nomore) need_add(&gl, e, end);
            }
        }
        if (f) {
            tx |= f->real != f->id;
            if (cp[i].srcBinding == var_binding(f) && (end = cp[i].srcArrayElement + cp[i].descriptorCount) > f->cap) {
                tx = 1;
                if (!nomore && !f->init_null) need_add(&gl, f, end);
            }
        }
    }
    if (gl.n) {
        if (me) rd_exit(me), me = NULL;
        int failed = 0;
        for (uint32_t i = 0; i < gl.n; i++) failed |= grow(g, device, gl.s[i], gl.need[i], "written past its size") != 0;
        /* growth failed (or kept racing): go on with what fits (writes past the size left out, logged by grow) */
        if (failed || ++tries >= 8) nomore = 1;
        open = 1; /* a set that grew whole is full now; the mark costs nothing to take again */
        goto again;
    }
    if (!tx) { /* nothing moved, nothing past a size: the call as the app made it */
        g->update(device, nw, w, nc, cp);
        if (me) rd_exit(me);
        if (__builtin_expect(g->sv_on, 0)) sv_note_all(g, nw, w, nc, cp); /* VKBRIDGE_SV_SIZE */
        return;
    }
    /* translate; null tails past cap kept as "the rest is null"; copies from a null rest become null writes */
    VkWriteDescriptorSet w2[DG_RES];
    VkCopyDescriptorSet c2[DG_RES];
    uint32_t kw = 0, kc = 0, nnull = 0;
    struct { VkDescriptorSet dst; uint32_t binding, elem, count; VkDescriptorType type; } nl[DG_RES];
    for (uint32_t i = 0; i < nw; i++) {
        w2[kw] = w[i];
        dg_set *e = rw[i];
        if (e) {
            w2[kw].dstSet = e->real;
            if (w[i].dstBinding == var_binding(e) && w[i].dstArrayElement + w[i].descriptorCount > e->cap) {
                uint32_t trim;
                int nt;
                uint32_t need = write_need(e, &w[i], &trim, &nt);
                if (nt) {
                    /* nulls past the size (vkd3d's zero-fill): kept as "the rest is null" - written null when it grows
                     * (over descriptors the app never wrote, which were undefined: harmless) */
                    if (!__atomic_exchange_n(&e->init_null, 1, __ATOMIC_RELAXED)) __atomic_add_fetch(&g->null_kept, 1, __ATOMIC_RELAXED);
                    if (!trim) continue;
                    w2[kw].descriptorCount = trim;
                } else if (need > e->cap) { /* growth failed */
                    if (w[i].dstArrayElement >= e->cap) continue;
                    w2[kw].descriptorCount = e->cap - w[i].dstArrayElement;
                }
            }
        }
        kw++;
    }
    for (uint32_t i = 0; i < nc; i++) {
        c2[kc] = cp[i];
        dg_set *e = rd_[i], *f = rs[i];
        if (e) c2[kc].dstSet = e->real;
        if (f) c2[kc].srcSet = f->real;
        if (e && cp[i].dstBinding == var_binding(e) && cp[i].dstArrayElement + cp[i].descriptorCount > e->cap) {
            if (cp[i].dstArrayElement >= e->cap) continue; /* growth failed */
            c2[kc].descriptorCount = e->cap - cp[i].dstArrayElement;
        }
        if (f && cp[i].srcBinding == var_binding(f) && cp[i].srcArrayElement + c2[kc].descriptorCount > f->cap) {
            uint32_t in = cp[i].srcArrayElement >= f->cap ? 0 : f->cap - cp[i].srcArrayElement;
            uint32_t rest = c2[kc].descriptorCount - in;
            if (f->init_null && nullable(f->L->b[f->L->var].descriptorType)) {
                nl[nnull].dst = c2[kc].dstSet;
                nl[nnull].binding = cp[i].dstBinding;
                nl[nnull].elem = cp[i].dstArrayElement + in;
                nl[nnull].count = rest;
                nl[nnull].type = f->L->b[f->L->var].descriptorType;
                nnull++;
                __atomic_add_fetch(&g->null_copies, 1, __ATOMIC_RELAXED);
            }
            if (!in) continue;
            c2[kc].descriptorCount = in;
        }
        kc++;
    }
    if (kw || kc) g->update(device, kw, w2, kc, c2);
    for (uint32_t i = 0; i < nnull; i++) {
        /* a copy of descriptors past the source's size, which the app null-filled: nulls, written as such */
        dg_layout tmp = {0};
        VkDescriptorSetLayoutBinding b = {nl[i].binding, nl[i].type, 0, 0, NULL};
        tmp.b = &b;
        tmp.var = 0;
        tmp.n = 1;
        write_nulls(g, device, &tmp, nl[i].dst, nl[i].elem, nl[i].elem + nl[i].count);
    }
    if (me) rd_exit(me);
    if (__builtin_expect(g->sv_on, 0)) sv_note_all(g, nw, w, nc, cp); /* VKBRIDGE_SV_SIZE */
}


static VKAPI_ATTR void VKAPI_CALL dg_UpdateDescriptorSets(VkDevice device, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                          const VkCopyDescriptorSet *cp)
{
    vkb_srv_tls *tl;
    vkb_dgrow *g = cur_tl(&tl);
    if (!__atomic_load_n(&g->nset, __ATOMIC_ACQUIRE)) {
        g->update(device, nw, w, nc, cp);
        return;
    }
    if (__builtin_expect(nw > DG_RES || nc > DG_RES, 0)) {
        int any = 0;
        for (uint32_t i = 0; i < nw && !any; i++) any = find(g, w[i].dstSet) != NULL;
        for (uint32_t i = 0; i < nc && !any; i++) any = find(g, cp[i].dstSet) || find(g, cp[i].srcSet);
        if (!any) {
            g->update(device, nw, w, nc, cp);
            return;
        }
        for (uint32_t i = 0; i < nw; i += DG_RES) dg_UpdateDescriptorSets(device, nw - i < DG_RES ? nw - i : DG_RES, w + i, 0, NULL);
        for (uint32_t i = 0; i < nc; i += DG_RES) dg_UpdateDescriptorSets(device, 0, NULL, nc - i < DG_RES ? nc - i : DG_RES, cp + i);
        return;
    }
    if (nw + nc == 1) { /* vkd3d's usual call: one write or one copy (CreateShaderResourceView, CopyDescriptorsSimple) */
        dg_set *e = find(g, nw ? w->dstSet : cp->dstSet), *f = nw ? NULL : find(g, cp->srcSet);
        if (!e && !f) {
            g->update(device, nw, w, nc, cp);
            return;
        }
        int op = (e && !__atomic_load_n(&e->full, __ATOMIC_ACQUIRE)) || (f && !__atomic_load_n(&f->full, __ATOMIC_ACQUIRE));
        dg_rd *me = op ? rd_enter(tl) : NULL;
        if (!(op && ((e && __atomic_load_n(&e->growing, __ATOMIC_SEQ_CST)) || (f && __atomic_load_n(&f->growing, __ATOMIC_SEQ_CST))))) {
            int far = nw ? past(e, w->dstBinding, w->dstArrayElement, w->descriptorCount)
                         : past(e, cp->dstBinding, cp->dstArrayElement, cp->descriptorCount) ||
                               past(f, cp->srcBinding, cp->srcArrayElement, cp->descriptorCount);
            if (!far) {
                if (!moved(e) && !moved(f)) g->update(device, nw, w, nc, cp);
                else if (nw) {
                    VkWriteDescriptorSet w1 = *w;
                    w1.dstSet = e->real;
                    g->update(device, 1, &w1, 0, NULL);
                } else {
                    VkCopyDescriptorSet c1 = *cp;
                    if (e) c1.dstSet = e->real;
                    if (f) c1.srcSet = f->real;
                    g->update(device, 0, NULL, 1, &c1);
                }
                if (me) rd_exit(me);
                if (__builtin_expect(g->sv_on, 0) && e && e->watch) /* VKBRIDGE_SV_SIZE */
                    sv_note(g, e, nw ? w->dstBinding : cp->dstBinding, nw ? w->dstArrayElement : cp->dstArrayElement,
                            nw ? w->descriptorCount : cp->descriptorCount);
                return;
            }
        }
        if (me) rd_exit(me); /* growing, moved or past a size: the slow path */
        update_slow(g, tl, device, nw, w, nc, cp);
        return;
    }
    /* Several: one pass inside a mark (taken whatever the sets: it costs a store) - each handle looked up once (one the call
     * repeats, as vkd3d's copies from one heap to another do, not again), each set's growing flag read once in a row. A call
     * whose sets were never moved and that reaches nothing past a size goes to the driver as the app made it. */
    for (;;) {
        dg_rd *me = rd_enter(tl);
        VkDescriptorSet lh = VK_NULL_HANDLE, lh2 = VK_NULL_HANDLE;
        dg_set *le = NULL, *le2 = NULL, *pe = NULL, *busy = NULL;
        int far = 0, mv = 0;
#define LOOK(h) ((h) == lh ? le : (h) == lh2 ? le2 : (lh2 = lh, le2 = le, lh = (h), le = find(g, (h))))
#define SEE(e, b, first, count)                                                                                                            \
        do {                                                                                                                               \
            if (e) {                                                                                                                       \
                if ((e) != pe && __atomic_load_n(&(e)->growing, __ATOMIC_SEQ_CST)) busy = (e);                                             \
                pe = (e);                                                                                                                  \
                far |= past((e), (b), (first), (count));                                                                                   \
                mv |= moved(e);                                                                                                            \
            }                                                                                                                              \
        } while (0)
        for (uint32_t i = 0; i < nw; i++) {
            dg_set *e = LOOK(w[i].dstSet);
            SEE(e, w[i].dstBinding, w[i].dstArrayElement, w[i].descriptorCount);
        }
        for (uint32_t i = 0; i < nc; i++) {
            dg_set *e = LOOK(cp[i].dstSet);
            SEE(e, cp[i].dstBinding, cp[i].dstArrayElement, cp[i].descriptorCount);
            dg_set *f = LOOK(cp[i].srcSet);
            SEE(f, cp[i].srcBinding, cp[i].srcArrayElement, cp[i].descriptorCount);
        }
#undef SEE
#undef LOOK
        if (busy) { /* a set being moved: wait for its growth (it holds the mutex), then look again */
            rd_exit(me);
            pthread_mutex_lock(&busy->mu);
            pthread_mutex_unlock(&busy->mu);
            continue;
        }
        if (!far) {
            if (mv) update_moved(g, device, nw, w, nc, cp);
            else g->update(device, nw, w, nc, cp);
            rd_exit(me);
            if (__builtin_expect(g->sv_on, 0)) sv_note_all(g, nw, w, nc, cp); /* VKBRIDGE_SV_SIZE */
            return;
        }
        rd_exit(me);
        update_slow(g, tl, device, nw, w, nc, cp);
        return;
    }
}

static VKAPI_ATTR void VKAPI_CALL dg_UpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate t,
                                                                     const void *data)
{
    vkb_srv_tls *tl;
    vkb_dgrow *g = cur_tl(&tl);
    dg_set *e = __atomic_load_n(&g->nset, __ATOMIC_ACQUIRE) ? find(g, set) : NULL;
    if (!e) {
        g->update_tmpl(device, set, t, data);
        return;
    }
    if (!__atomic_load_n(&e->full, __ATOMIC_ACQUIRE) && grow(g, device, e, e->asked, "template update") == 0)
        __atomic_add_fetch(&g->whole_tmpl, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&e->full, __ATOMIC_ACQUIRE)) {
        if (e->watch) __atomic_add_fetch(&e->sv->tmpl, 1, __ATOMIC_RELAXED); /* VKBRIDGE_SV_SIZE: its reach is not seen */
        g->update_tmpl(device, e->real, t, data);
        return;
    }
    /* growth failed: the set as it is, inside a mark */
    for (;;) {
        dg_rd *me = rd_enter(tl);
        if (!__atomic_load_n(&e->growing, __ATOMIC_SEQ_CST)) {
            g->update_tmpl(device, e->real, t, data);
            rd_exit(me);
            return;
        }
        rd_exit(me);
        pthread_mutex_lock(&e->mu);
        pthread_mutex_unlock(&e->mu);
    }
}

/* ------------------------------------------------------------------ binds: a bound set is whole */

static VkDescriptorSet bound_set(vkb_dgrow *g, VkDevice device, VkDescriptorSet s)
{
    vkb_srv_tls *tl = &vkb_srv_tl;
    dg_set *e = find(g, s);
    if (!e) return s;
    if (!__atomic_load_n(&e->full, __ATOMIC_ACQUIRE)) {
        if (grow(g, device, e, e->asked, "bound") == 0) __atomic_add_fetch(&g->whole_bind, 1, __ATOMIC_RELAXED);
    }
    if (!__atomic_load_n(&e->bound, __ATOMIC_RELAXED) && !__atomic_exchange_n(&e->bound, 1, __ATOMIC_RELAXED) && e->watch) sv_bound(g, e);
    if (__atomic_load_n(&e->full, __ATOMIC_ACQUIRE)) return e->real; /* never moves again */
    for (;;) { /* growth failed: the set as it is now */
        dg_rd *me = rd_enter(tl);
        if (!__atomic_load_n(&e->growing, __ATOMIC_SEQ_CST)) {
            VkDescriptorSet r = e->real;
            rd_exit(me);
            return r;
        }
        rd_exit(me);
        pthread_mutex_lock(&e->mu);
        pthread_mutex_unlock(&e->mu);
    }
}

static void VKAPI_CALL dg_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first,
                                                uint32_t n, const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
    vkb_dgrow *g = cur();
    if (!__atomic_load_n(&g->nset, __ATOMIC_ACQUIRE) || n > 64) {
        g->bind(cb, bp, layout, first, n, sets, ndyn, dyn);
        return;
    }
    VkDescriptorSet s[64];
    vkb_srv_table *t = vkb_srv_current_table();
    for (uint32_t i = 0; i < n; i++) s[i] = bound_set(g, t->device, sets[i]);
    g->bind(cb, bp, layout, first, n, s, ndyn, dyn);
}

static void VKAPI_CALL dg_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info)
{
    vkb_dgrow *g = cur();
    uint32_t n = info->descriptorSetCount;
    if (!__atomic_load_n(&g->nset, __ATOMIC_ACQUIRE) || n > 64) {
        g->bind2(cb, info);
        return;
    }
    VkDescriptorSet s[64];
    vkb_srv_table *t = vkb_srv_current_table();
    for (uint32_t i = 0; i < n; i++) s[i] = bound_set(g, t->device, info->pDescriptorSets[i]);
    VkBindDescriptorSetsInfo i2 = *info;
    i2.pDescriptorSets = s;
    g->bind2(cb, &i2);
}

/* ------------------------------------------------------------------ install */

void vkb_descgrow_device_init(vkb_srv_table *t)
{
    if (t->id >= 4096) return;
    const char *v = vkb_srv_env("VKBRIDGE_DESC_GROW");
    const char *sz = vkb_srv_env("VKBRIDGE_SV_SIZE");
    int sv = sz && *sz && strcmp(sz, "0");
    if (!(v && *v && strcmp(v, "0"))) {
        if (sv) VKB_INFO("device %u: VKBRIDGE_SV_SIZE=1 acts only with VKBRIDGE_DESC_GROW=1: nothing watched", t->id);
        return;
    }
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateDescriptorSetLayout || !dt->vkDestroyDescriptorSetLayout || !dt->vkCreatePipelineLayout || !dt->vkCreateDescriptorPool ||
        !dt->vkDestroyDescriptorPool || !dt->vkResetDescriptorPool || !dt->vkAllocateDescriptorSets || !dt->vkFreeDescriptorSets ||
        !dt->vkUpdateDescriptorSets || !dt->vkCmdBindDescriptorSets)
        return;
    vkb_dgrow *g = calloc(1, sizeof(*g));
    if (!g) return;
    pthread_mutex_init(&g->lock, NULL);
    g->dev_id = t->id;
    g->create_dsl = dt->vkCreateDescriptorSetLayout;
    g->destroy_dsl = dt->vkDestroyDescriptorSetLayout;
    g->create_pl = dt->vkCreatePipelineLayout;
    g->create_pool = dt->vkCreateDescriptorPool;
    g->destroy_pool = dt->vkDestroyDescriptorPool;
    g->reset_pool = dt->vkResetDescriptorPool;
    g->allocate = dt->vkAllocateDescriptorSets;
    g->free_sets = dt->vkFreeDescriptorSets;
    g->update = dt->vkUpdateDescriptorSets;
    g->update_tmpl = dt->vkUpdateDescriptorSetWithTemplate;
    g->bind = dt->vkCmdBindDescriptorSets;
    g->bind2 = dt->vkCmdBindDescriptorSets2;
    dt->vkCreateDescriptorSetLayout = dg_CreateDescriptorSetLayout;
    dt->vkDestroyDescriptorSetLayout = dg_DestroyDescriptorSetLayout;
    dt->vkCreatePipelineLayout = dg_CreatePipelineLayout;
    dt->vkDestroyDescriptorPool = dg_DestroyDescriptorPool;
    dt->vkResetDescriptorPool = dg_ResetDescriptorPool;
    dt->vkAllocateDescriptorSets = dg_AllocateDescriptorSets;
    dt->vkFreeDescriptorSets = dg_FreeDescriptorSets;
    dt->vkUpdateDescriptorSets = dg_UpdateDescriptorSets;
    if (g->update_tmpl) dt->vkUpdateDescriptorSetWithTemplate = dg_UpdateDescriptorSetWithTemplate;
    dt->vkCmdBindDescriptorSets = dg_CmdBindDescriptorSets;
    if (g->bind2) dt->vkCmdBindDescriptorSets2 = dg_CmdBindDescriptorSets2;
    VKB_INFO("device %u: descriptor heap sets grown on demand (VKBRIDGE_DESC_GROW): sets of %u+ variable descriptors no pipeline layout names "
             "start at %u, grow as written, whole when bound", t->id, DG_BIG, DG_START);
    if (sv) {
        if (strcmp(sz, "1")) VKB_INFO("device %u: VKBRIDGE_SV_SIZE=%s: this build only learns (as =1)", t->id, sz);
        sv_init(g, t);
    }
    pthread_mutex_lock(&sv_mu);
    states[t->id] = g;
    pthread_mutex_unlock(&sv_mu);
}

void vkb_descgrow_device_destroy(vkb_srv_table *t)
{
    if (t->id >= 4096 || !states[t->id]) return;
    vkb_dgrow *g = states[t->id];
    int sv = g->sv_on;
    if (sv) { /* the table and the file; the tick waits for this device's end (sv_mu held to the end) */
        pthread_mutex_lock(&sv_mu);
        pthread_mutex_lock(&g->lock);
        sv_table(g, 0, "the device's end");
        sv_save(g);
        pthread_mutex_unlock(&g->lock);
    }
    if (g->made || g->full_from_start)
        VKB_INFO("device %u: descriptor heap sets grown on demand: %llu made small, %llu whole from the start (layout in a pipeline layout), "
                 "%llu growths (%llu whole at a bind, %llu at a template update, %llu failed); null fills kept %llu, null copies %llu; live small "
                 "sets hold %llu of %llu descriptors asked", t->id, (unsigned long long)g->made, (unsigned long long)g->full_from_start,
                 (unsigned long long)g->grown, (unsigned long long)g->whole_bind, (unsigned long long)g->whole_tmpl,
                 (unsigned long long)g->failed, (unsigned long long)g->null_kept, (unsigned long long)g->null_copies,
                 (unsigned long long)g->held_sum, (unsigned long long)g->asked_sum);
    vkb_dispatch *dt = &t->dt;
    dt->vkCreateDescriptorSetLayout = g->create_dsl;
    dt->vkDestroyDescriptorSetLayout = g->destroy_dsl;
    dt->vkCreatePipelineLayout = g->create_pl;
    dt->vkDestroyDescriptorPool = g->destroy_pool;
    dt->vkResetDescriptorPool = g->reset_pool;
    dt->vkAllocateDescriptorSets = g->allocate;
    dt->vkFreeDescriptorSets = g->free_sets;
    dt->vkUpdateDescriptorSets = g->update;
    if (g->update_tmpl) dt->vkUpdateDescriptorSetWithTemplate = g->update_tmpl;
    dt->vkCmdBindDescriptorSets = g->bind;
    if (g->bind2) dt->vkCmdBindDescriptorSets2 = g->bind2;
    pthread_mutex_lock(&g->lock);
    while (g->all) {
        dg_set *e = g->all;
        g->all = e->next;
        drop_rec(g, t->device, e);
    }
    for (unsigned i = 0; i < DG_LBUCKETS; i++)
        while (g->layouts[i]) {
            dg_layout *L = g->layouts[i];
            g->layouts[i] = L->next;
            unref_layout(g, t->device, L);
        }
    pthread_mutex_unlock(&g->lock);
    pthread_mutex_destroy(&g->lock);
    free(g->sv);
    free(g);
    states[t->id] = NULL;
    if (sv) pthread_mutex_unlock(&sv_mu);
}
