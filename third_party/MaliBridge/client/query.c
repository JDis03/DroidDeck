/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Query results answered from a client-side mirror.
 *
 * Deep Rock Galactic (DX11 through DXVK 3.1, tablet) made ~10,400 vkGetQueryPoolResults round
 * trips a second, occlusion and timestamp queries polled one by one, most of them already ready:
 * each one blocks a game thread for 50-100 us, and the game ran at 13.9 fps with the GPU mostly
 * idle. The quiet window in icd.c only helps polls that come back not ready.
 *
 * So every occlusion/timestamp pool gets a small buffer in shared, verified-coherent memory:
 *   u64 value[count]   the query's result, written by the GPU; PENDING (all ones) while it has none
 * A primary command buffer that ends queries (vkCmdEndQuery[Indexed], vkCmdWriteTimestamp[2],
 * including those of the secondaries it executes) gets, appended at vkEndCommandBuffer:
 *   barrier; vkCmdCopyQueryPoolResults(64-bit, WAIT) -> value[]; barrier transfer -> host
 * vkResetQueryPool sets value[] to PENDING from the host; vkCmdResetQueryPool is followed by a
 * vkCmdFillBuffer(PENDING) of value[] at the same place in the stream (both legal only outside
 * render passes), which, like the reset itself, takes effect when it executes.
 *
 * One word per query, not a value and a separate "ready" word (v0.5.4.1 and before): Batman:
 * Arkham Asylum (UE3 through DXVK, Galaxy Tab S12+, issue #37) read walls as 0 samples, a reused
 * slot's old value, and drew the lit rooms behind them. Nothing orders the host's view of two GPU
 * writes to different places before a fence wait: a GPU cache can write the ready word's line back
 * before the value's, however the commands are ordered on the GPU. Writes to one place are seen in
 * order, so a reader now sees PENDING or this use's value, never the last use's. No real result is
 * all ones: occlusion counts are far below it, and a timestamp would have to run for centuries.
 *
 * A query is answered from the mirror only while it is "mirrored": set when a command buffer
 * appended its copy and by a host reset (value PENDING), cleared by a command buffer that ended it
 * but could not copy it (a queue family without graphics/compute). Anything else (unmirrored queries, other
 * query types, VK_QUERY_RESULT_WITH_STATUS_BIT_KHR, WAIT on a query not ready yet) goes to the
 * server as before. Limit: a multiview render pass ends N consecutive queries per vkCmdEndQuery;
 * only the first is copied; the others (mirrored by a host reset) are found by the stuck-query
 * check below, which asks the server about a query the mirror has said "not ready" for too long.
 *
 * VKBRIDGE_QUERY_MIRROR=0 turns this off, VKBRIDGE_QUERY_MIRROR_OCCLUSION=0 for occlusion pools only;
 * VKBRIDGE_QUERY_STUCK_MS sets the stuck-query time; late pools are read in blocks (below; on by default, VKBRIDGE_QUERY_BATCH=0 off).
 */
#define _GNU_SOURCE
#include "vkb_client.h"
#include "gen/vkb_client_gen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* the counted query-reads line (below, "counted reads") */
static int qstat_on(void);
static uint64_t qs_now_ns(void);
static void qstat_line(uint64_t now, int end);

#define PENDING (~(uint64_t)0)

typedef struct vkb_qmirror {
    VkQueryPool pool;
    VkQueryType type;
    uint32_t count;
    VkBuffer buf;            /* the slab's buffer (shared with other pools) */
    VkDeviceSize off;        /* this pool's first byte in it (8-byte slots, count of them) */
    struct qslab *slab;
    uint64_t *value;         /* per query, atomic; PENDING = no result yet */
    uint8_t *mirrored;       /* per query, atomic */
    uint32_t *nr_polls;      /* per query: not-ready answers from the mirror in a row (stuck_ask) */
    uint32_t *nr_since;      /* per query: ms clock of the first of them */
    uint32_t late;           /* atomic: a query of this pool was found done on the GPU while the mirror said not ready (stuck_ask) */
    uint32_t probe_at;       /* atomic: ms clock of this pool's last late probe (stuck_ask), 0 = none yet */
    /* Batched reads of a late pool (vkb_query_batch_read). gen per query, atomic: +1 before and +1 after a host reset (odd = one
     * in flight), +2 at each vkCmdResetQueryPool and each end recorded; 0 = never touched. */
    uint32_t *gen;
    uint32_t gpu_reset;      /* atomic: a vkCmdResetQueryPool of this pool was recorded: no kept answers, ever */
    struct vkb_qkept *kept;  /* atomic pointer, made when the pool first reads in a batch */
    /* VKBRIDGE_QUERY_AHEAD (ahead_send): per query {gen, value} written by the server (CPU) beside value[] in the slab, gen 0 while it
     * writes (a seqlock); never written by the GPU. slots = count (value[]) + 2 * count with the switch on, count without. */
    uint64_t *ans;
    uint32_t slots;
    uint32_t ahead_at;       /* atomic: ms clock of this pool's last read sent ahead (at most one per LATE_MS) */
    uint32_t ahead_dry;      /* atomic: ms clock since when reads were sent ahead with no answer used (0 = an answer came) */
} vkb_qmirror;

/* Answers a batched read brought for queries not asked: val[q] is query q's result for the use gen[q] named (0 = none kept). Read
 * and written under lock. */
typedef struct vkb_qkept {
    pthread_mutex_t lock;
    uint64_t *val;
    uint32_t *gen;
} vkb_qkept;

typedef struct vkb_qop {
    vkb_qmirror *m;
    uint32_t first, count;
    uint32_t reset;          /* 0: ended (count 1), 1: reset on the GPU */
} vkb_qop;

/* Mirror memory: pools' 8-byte result slots come from slabs, one VkBuffer + host-coherent shared VkDeviceMemory (dma-buf fd + mmap)
 * each, instead of a buffer + memory + fd + mapping a pool (a DXVK pool is 128 queries = 1 KB of a page; vkd3d games and DXVK
 * ones alike create hundreds). A slab is 64 KB (a bigger pool gets one of its own size); free space is a sorted list of extents;
 * a slab with no pool left is freed, except one empty slab kept so a create/destroy loop does not allocate each time.
 * All of it under qm->lock; the driver calls (create / destroy a slab) are made without it. */
#define QSLAB_SLOTS 8192u /* 64 KB */
typedef struct qext { uint32_t off, len; } qext;
typedef struct qslab {
    struct qslab *next;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint64_t *base;
    uint32_t slots, used;    /* used: slots handed out */
    qext *free_ext;          /* sorted by off, coalesced */
    uint32_t nfree, capfree;
} qslab;

typedef struct vkb_qm_dev {
    vkb_map pools;           /* VkQueryPool -> vkb_qmirror* */
    qslab *slabs;
    uint32_t nslabs, slab_allocs, pool_count; /* slabs now, slabs ever made, mirrored pools ever */
    pthread_mutex_t lock;
    int disabled;            /* no coherent shared memory type, or switched off */
    int fam_known;
    uint32_t fam_count;
    VkQueueFlags *fam_flags;
} vkb_qm_dev;

static void batch_totals(void);
static int batch_on(void);
static int ahead_on(void);
static void ahead_totals(void);

/* VKBRIDGE_QUERY_MIRROR_OCCLUSION=0 (guest env): occlusion results from the server, timestamps
 * still from the mirror. For a game whose occlusion results would still come wrong from the mirror
 * on some driver (a per-game preset), at the cost of its round trips. */
static int occlusion_mirrored(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_QUERY_MIRROR_OCCLUSION");
        v = !(e && !strcmp(e, "0"));
        if (!v) VKB_INFO("query mirror: occlusion results from the server (VKBRIDGE_QUERY_MIRROR_OCCLUSION=0), timestamps mirrored");
    }
    return v;
}

static int mirror_enabled(void)
{
    static int v = -1;
    if (v < 0) {
        v = vkb_query_mirror_wanted(); /* the guest's VKBRIDGE_QUERY_MIRROR, else the server's switch */
    }
    return v;
}

/* No mirror in vkd3d-proton processes, on every GPU (qmirror,  11-26; before: only the drivers listed below).
 * Why: vkd3d-proton resolves D3D12 queries on the GPU (vkCmdCopyQueryPoolResults into the app's buffer) and reads none from the
 * host: 0 'query reads' lines in every vkd3d process of the saved logs (RE2/3/4/7/8, Elden Ring, DMC5, Forza, P3R ... on the
 * counted-reads builds), so in its processes the mirror only adds commands to every query reset / timestamp / resolve command buffer
 * (a barrier + vkCmdFillBuffer on reset, a barrier + vkCmdCopyQueryPoolResults(WAIT) + a TRANSFER->HOST barrier at the end) and
 * a buffer + memory + dma-buf + mmap a pool. Nothing is lost: with the mirror off every host read goes to the server, which
 * answers it correctly (the same path as VKBRIDGE_QUERY_MIRROR=0); a vkd3d process that did read would show 'mirror off N' in the
 * counted-reads line and logs one line of its own (vkb_query_results).
 * The first reason it was added (built-in list, why 1): Mali-G2-Ultra (Xiaomi XRing O3, r56 beta) failed vkEndCommandBuffer (-1, then
 * a SIGSEGV at 0x18 inside its End) on vkd3d-proton's query-reset and timestamp command buffers carrying the mirror's barrier +
 * vkCmdFillBuffer / vkCmdCopyQueryPoolResults, 20-44 s into every DX12 game on those phones (players' logs, 0.5.5.3 and 0.5.6);
 * DXVK games there run. PowerVR BXM crashes at the mirror copy too (11-19).
 * VKBRIDGE_QUERY_MIRROR_VKD3D_OFF: "none" = no rule (the mirror stays, the old default on other GPUs); "any" or unset = every
 * GPU; otherwise comma-separated parts of the GPU's name.
 * Returns 0 (mirror stays), 1 (a GPU of the built-in failing list), 2 (the switch's own list or "any": a test or proof run) or
 * 3 (the default rule: vkd3d-proton reads nothing from the host). */
static int vkd3d_mirror_off(const vkb_device *d)
{
    if (!d->instance || !d->instance->vkd3d) return 0;
    const char *e = getenv("VKBRIDGE_QUERY_MIRROR_VKD3D_OFF");
    const char *name = d->pd->caps.real_props.deviceName;
    if (!e || !*e) return strstr(name, "Mali-G2-Ultra") ? 1 : 3;
    if (!strcmp(e, "none")) return 0;
    if (!strcmp(e, "any")) return 2;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", e);
    for (char *save = NULL, *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save))
        if (*t && strstr(name, t)) return 2;
    return 0;
}

void vkb_query_init_device(vkb_device *d)
{
    vkb_qm_dev *qm = calloc(1, sizeof(*qm));
    if (!qm) return;
    vkb_map_init(&qm->pools);
    pthread_mutex_init(&qm->lock, NULL);
    qm->disabled = !mirror_enabled() || d->pd->info.strategy == VKB_MEM_NONE || !d->pd->info.coherent_types;
    int why = qm->disabled ? 0 : vkd3d_mirror_off(d);
    if (why) {
        qm->disabled = 1;
        static int said;
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
            const char *e = getenv("VKBRIDGE_QUERY_MIRROR_VKD3D_OFF");
            char reason[160];
            if (why == 1)
                snprintf(reason, sizeof(reason), "this driver fails command buffers that hold the mirror's fill/copy");
            else if (why == 3)
                snprintf(reason, sizeof(reason), "default rule (VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=none keeps it)");
            else
                snprintf(reason, sizeof(reason), "turned off by VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=%s", e ? e : "");
            vkb_log_info_always("query mirror: off in this vkd3d-proton process on %s (driver 0x%08x): %s; vkd3d-proton reads no query "
                                "results from the host, so nothing is lost", d->pd->caps.real_props.deviceName,
                                d->pd->caps.real_props.driverVersion, reason);
        }
    }
    d->qm = qm;
}

static void slab_destroy(vkb_device *d, qslab *sl)
{
    extern VKAPI_ATTR void VKAPI_CALL vkb_ep_vkDestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks *);
    extern VKAPI_ATTR void VKAPI_CALL vkb_ep_vkFreeMemory(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *);
    if (sl->buf) vkb_ep_vkDestroyBuffer((VkDevice)d, sl->buf, NULL);
    if (sl->mem) vkb_ep_vkFreeMemory((VkDevice)d, sl->mem, NULL);
    free(sl->free_ext);
    free(sl);
}

/* first fit; 1 and *off set when n slots were taken */
static int slab_take(qslab *sl, uint32_t n, uint32_t *off)
{
    for (uint32_t i = 0; i < sl->nfree; i++) {
        if (sl->free_ext[i].len < n) continue;
        *off = sl->free_ext[i].off;
        sl->free_ext[i].off += n;
        sl->free_ext[i].len -= n;
        if (!sl->free_ext[i].len) {
            memmove(&sl->free_ext[i], &sl->free_ext[i + 1], (sl->nfree - i - 1) * sizeof(qext));
            sl->nfree--;
        }
        sl->used += n;
        return 1;
    }
    return 0;
}

/* gives n slots back, merged with the extents next to them; 0 when it could not grow its list (the slots stay lost until the slab goes) */
static int slab_give(qslab *sl, uint32_t off, uint32_t n)
{
    uint32_t i = 0;
    while (i < sl->nfree && sl->free_ext[i].off < off) i++;
    int merge_prev = i && sl->free_ext[i - 1].off + sl->free_ext[i - 1].len == off;
    int merge_next = i < sl->nfree && off + n == sl->free_ext[i].off;
    sl->used -= n;
    if (merge_prev) {
        sl->free_ext[i - 1].len += n;
        if (merge_next) {
            sl->free_ext[i - 1].len += sl->free_ext[i].len;
            memmove(&sl->free_ext[i], &sl->free_ext[i + 1], (sl->nfree - i - 1) * sizeof(qext));
            sl->nfree--;
        }
        return 1;
    }
    if (merge_next) {
        sl->free_ext[i].off = off;
        sl->free_ext[i].len += n;
        return 1;
    }
    if (sl->nfree == sl->capfree) {
        uint32_t cap = sl->capfree ? sl->capfree * 2 : 8;
        qext *g = realloc(sl->free_ext, cap * sizeof(qext));
        if (!g) return 0;
        sl->free_ext = g;
        sl->capfree = cap;
    }
    memmove(&sl->free_ext[i + 1], &sl->free_ext[i], (sl->nfree - i) * sizeof(qext));
    sl->free_ext[i].off = off;
    sl->free_ext[i].len = n;
    sl->nfree++;
    return 1;
}

static void mirror_free(vkb_device *d, vkb_qmirror *m)
{
    vkb_qm_dev *qm = d->qm;
    qslab *dead = NULL;
    if (m->slab && qm) {
        qslab *sl = m->slab;
        pthread_mutex_lock(&qm->lock);
        slab_give(sl, (uint32_t)(m->off / 8), m->slots);
        if (!sl->used) {
            /* empty: freed, except one empty standard slab stays (a create/destroy loop would otherwise allocate every time) */
            int other_empty = 0;
            for (qslab *o = qm->slabs; o; o = o->next)
                if (o != sl && !o->used && o->slots == QSLAB_SLOTS) other_empty = 1;
            if (sl->slots != QSLAB_SLOTS || other_empty) {
                for (qslab **pp = &qm->slabs; *pp; pp = &(*pp)->next)
                    if (*pp == sl) {
                        *pp = sl->next;
                        break;
                    }
                qm->nslabs--;
                dead = sl;
            }
        }
        pthread_mutex_unlock(&qm->lock);
    }
    if (dead) slab_destroy(d, dead);
    if (m->kept) {
        pthread_mutex_destroy(&m->kept->lock);
        free(m->kept->val);
        free(m->kept->gen);
        free(m->kept);
    }
    free(m->gen);
    free(m->mirrored);
    free(m->nr_polls);
    free(m->nr_since);
    free(m);
}

/* one slab of the given size: buffer + coalesced-free shared memory, mapped; NULL on failure (the caller says so) */
static qslab *slab_make(vkb_device *d, uint32_t slots)
{
    extern VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkCreateBuffer(VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *);
    extern VKAPI_ATTR void VKAPI_CALL vkb_ep_vkGetBufferMemoryRequirements(VkDevice, VkBuffer, VkMemoryRequirements *);
    extern VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *,
                                                                  VkDeviceMemory *);
    VkDevice device = (VkDevice)d;
    vkb_physdev *pd = d->pd;
    qslab *sl = calloc(1, sizeof(*sl));
    if (!sl) return NULL;
    sl->slots = slots;
    if (!(sl->free_ext = malloc(8 * sizeof(qext)))) goto fail;
    sl->capfree = 8;
    sl->free_ext[0].off = 0;
    sl->free_ext[0].len = slots;
    sl->nfree = 1;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (VkDeviceSize)slots * 8,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    if (vkb_create_buffer_sync(device, &bci, NULL, &sl->buf) != VK_SUCCESS) goto fail;
    VkMemoryRequirements req;
    vkb_ep_vkGetBufferMemoryRequirements(device, sl->buf, &req);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < pd->client_mem.memoryTypeCount && type == UINT32_MAX; i++) {
        if (!(req.memoryTypeBits & (1u << i)) || !pd->type_map[i].shared) continue;
        if (!(pd->info.coherent_types & (1u << pd->type_map[i].server_type))) continue;
        if (pd->type_map[i].cached) continue; /* CPU-cached pages need invalidates: the values would go stale */
        if (pd->client_mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) type = i;
    }
    if (type == UINT32_MAX) {
        VKB_INFO("query mirror: no coherent shared memory type for a buffer; query results stay on the wire");
        pthread_mutex_lock(&d->qm->lock);
        d->qm->disabled = 1;
        pthread_mutex_unlock(&d->qm->lock);
        goto fail;
    }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, type};
    if (vkb_ep_vkAllocateMemory(device, &ai, NULL, &sl->mem) != VK_SUCCESS) goto fail;
    if (vkb_wire_vkBindBufferMemory(device, sl->buf, sl->mem, 0) != VK_SUCCESS) goto fail;
    vkb_memory *vm = vkb_map_get(&d->memories, (uint64_t)sl->mem);
    if (!vm || !vm->ptr) goto fail;
    sl->base = (uint64_t *)vm->ptr;
    return sl;
fail:
    slab_destroy(d, sl);
    return NULL;
}

void vkb_query_destroy_device(vkb_device *d)
{
    if (qstat_on()) qstat_line(qs_now_ns(), 1); /* the window so far (process-wide counts) */
    vkb_qm_dev *qm = d->qm;
    if (!qm) return;
    batch_totals();
    ahead_totals();
    /* Pools the app never destroyed. */
    for (uint32_t i = 0; i < qm->pools.cap; i++)
        if (qm->pools.keys[i] && qm->pools.keys[i] != ~(uint64_t)0) mirror_free(d, qm->pools.vals[i]);
    vkb_map_destroy(&qm->pools);
    if (qm->pool_count) VKB_INFO("query mirror: %u pools mirrored, %u slabs of mirror memory made (%u still held at the end)", qm->pool_count, qm->slab_allocs, qm->nslabs);
    while (qm->slabs) {
        qslab *sl = qm->slabs;
        qm->slabs = sl->next;
        slab_destroy(d, sl);
    }
    pthread_mutex_destroy(&qm->lock);
    free(qm->fam_flags);
    free(qm);
    d->qm = NULL;
}

static vkb_qmirror *mirror_of(vkb_device *d, VkQueryPool pool)
{
    return d->qm && pool ? vkb_map_get(&d->qm->pools, (uint64_t)pool) : NULL;
}

static VkQueueFlags family_flags(vkb_device *d, uint32_t family)
{
    vkb_qm_dev *qm = d->qm;
    pthread_mutex_lock(&qm->lock);
    if (!qm->fam_known) {
        uint32_t n = 0;
        vkb_wire_vkGetPhysicalDeviceQueueFamilyProperties((VkPhysicalDevice)d->pd, &n, NULL);
        VkQueueFamilyProperties *p = calloc(n ? n : 1, sizeof(*p));
        qm->fam_flags = calloc(n ? n : 1, sizeof(*qm->fam_flags));
        if (p && qm->fam_flags) {
            vkb_wire_vkGetPhysicalDeviceQueueFamilyProperties((VkPhysicalDevice)d->pd, &n, p);
            for (uint32_t i = 0; i < n; i++) qm->fam_flags[i] = p[i].queueFlags;
            qm->fam_count = n;
        }
        free(p);
        qm->fam_known = 1;
    }
    VkQueueFlags f = family < qm->fam_count ? qm->fam_flags[family] : 0;
    pthread_mutex_unlock(&qm->lock);
    return f;
}

/* ------------------------------------------------------------------ pools */

static vkb_qmirror *mirror_create(vkb_device *d, VkQueryPool pool, uint32_t count)
{
    vkb_qm_dev *qm = d->qm;
    vkb_qmirror *m = calloc(1, sizeof(*m));
    if (!m || !(m->mirrored = calloc(count, 1)) || !(m->nr_polls = calloc(count, 4)) || !(m->nr_since = calloc(count, 4)) ||
        (batch_on() && !(m->gen = calloc(count, 4)))) { /* gen: only with the batch on (the default; VKBRIDGE_QUERY_BATCH=0 off) */
        if (m) {
            free(m->mirrored);
            free(m->nr_polls);
            free(m->nr_since);
        }
        free(m);
        return NULL;
    }
    m->pool = pool;
    m->count = count;
    m->slots = ahead_on() && m->gen ? 3 * count : count; /* value[] + the server's {gen, value} answers (VKBRIDGE_QUERY_AHEAD) */
    uint32_t slots = m->slots;
    qslab *sl = NULL;
    uint32_t off = 0;
    pthread_mutex_lock(&qm->lock);
    for (qslab *o = qm->slabs; o && !sl; o = o->next)
        if (o->slots - o->used >= slots && slab_take(o, slots, &off)) sl = o;
    pthread_mutex_unlock(&qm->lock);
    if (!sl) {
        qslab *ns = slab_make(d, slots <= QSLAB_SLOTS ? QSLAB_SLOTS : slots); /* a pool bigger than a slab gets one of its own size */
        if (!ns) goto fail;
        pthread_mutex_lock(&qm->lock);
        slab_take(ns, slots, &off); /* fresh: it fits */
        ns->next = qm->slabs;
        qm->slabs = ns;
        qm->nslabs++;
        qm->slab_allocs++;
        pthread_mutex_unlock(&qm->lock);
        sl = ns;
    }
    pthread_mutex_lock(&qm->lock);
    qm->pool_count++;
    pthread_mutex_unlock(&qm->lock);
    m->slab = sl;
    m->buf = sl->buf;
    m->off = (VkDeviceSize)off * 8;
    m->value = sl->base + off;
    for (uint32_t i = 0; i < count; i++) m->value[i] = PENDING; /* a reused range holds the last pool's values */
    if (slots > count) {
        m->ans = m->value + count;
        for (uint32_t i = 0; i < 2 * count; i++) __atomic_store_n(&m->ans[i], 0, __ATOMIC_RELAXED); /* gen 0: no answer */
    }
    return m;
fail:
    VKB_ONCE(VKB_LOG_WARN, "query mirror: a pool could not get its mirror; its results stay on the wire (logged once)");
    mirror_free(d, m);
    return NULL;
}

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkCreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo *pCreateInfo,
                                                        const VkAllocationCallbacks *pAllocator, VkQueryPool *pQueryPool)
{
    VkResult r = vkb_wire_vkCreateQueryPool(device, pCreateInfo, pAllocator, pQueryPool);
    if (r == VK_SUCCESS) vkb_qvis_pool_create(*pQueryPool, pCreateInfo);
    vkb_device *d = vkb_dev(device);
    if (r != VK_SUCCESS || !d->qm || d->qm->disabled || !pCreateInfo->queryCount) return r;
    if (pCreateInfo->queryType != VK_QUERY_TYPE_OCCLUSION && pCreateInfo->queryType != VK_QUERY_TYPE_TIMESTAMP) return r;
    if (pCreateInfo->queryType == VK_QUERY_TYPE_OCCLUSION && !occlusion_mirrored()) return r;
    vkb_qmirror *m = mirror_create(d, *pQueryPool, pCreateInfo->queryCount);
    if (m) m->type = pCreateInfo->queryType;
    if (m) vkb_map_put(&d->qm->pools, (uint64_t)*pQueryPool, m);
    return r;
}

/* The spec has every command that uses the pool completed before it is destroyed, and the
 * mirror's commands sit in those same command buffers: freeing it now is safe. */
VKAPI_ATTR void VKAPI_CALL vkb_ep_vkDestroyQueryPool(VkDevice device, VkQueryPool queryPool, const VkAllocationCallbacks *pAllocator)
{
    if (!queryPool) return;
    vkb_device *d = vkb_dev(device);
    vkb_wire_vkDestroyQueryPool(device, queryPool, pAllocator);
    vkb_qvis_pool_destroy(queryPool);
    vkb_query_pool_gone(queryPool);
    vkb_qmirror *m = d->qm ? vkb_map_remove(&d->qm->pools, (uint64_t)queryPool) : NULL;
    if (m) mirror_free(d, m);
}

/* DXVK resets queries from the host (~7,000 a second in Deep Rock Galactic). */
VKAPI_ATTR void VKAPI_CALL vkb_ep_vkResetQueryPool(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount)
{
    vkb_qmirror *m = mirror_of(vkb_dev(device), queryPool);
    if (m && firstQuery < m->count) {
        uint32_t end = queryCount > m->count - firstQuery ? m->count : firstQuery + queryCount;
        /* A reset query is unavailable until it is ended and that work runs, which is what
         * PENDING says: it stays mirrored. DXVK polls queries whose command buffer is
         * still recording; sent to the server, those were ~5,400 round trips a second in DRG. A
         * command buffer that ends one without being able to copy it unmirrors it (below). */
        for (uint32_t q = firstQuery; q < end; q++) {
            if (m->gen) __atomic_add_fetch(&m->gen[q], 1, __ATOMIC_SEQ_CST); /* odd: a reset on its way (vkb_query_batch_read keeps nothing) */
            __atomic_store_n(&m->value[q], PENDING, __ATOMIC_RELEASE);
            __atomic_store_n(&m->mirrored[q], 1, __ATOMIC_RELEASE);
            __atomic_store_n(&m->nr_polls[q], 0, __ATOMIC_RELAXED);
        }
    }
    vkb_qvis_reset(queryPool, firstQuery, queryCount);
    vkb_wire_vkResetQueryPool(device, queryPool, firstQuery, queryCount);
    vkb_query_host_reset_note(queryPool, firstQuery, queryCount); /* icd.c: reads keep the barrier until it has run */
    if (m && m->gen && firstQuery < m->count) {
        uint32_t end = queryCount > m->count - firstQuery ? m->count : firstQuery + queryCount;
        /* even again, after its seq is noted: a batched read that sees this gen finds the note */
        for (uint32_t q = firstQuery; q < end; q++) __atomic_add_fetch(&m->gen[q], 1, __ATOMIC_SEQ_CST);
    }
}

/* ------------------------------------------------------------------ recording */

static void qop_add(vkb_cmdbuf *cb, vkb_qmirror *m, uint32_t first, uint32_t count, uint32_t reset)
{
    if (cb->nqops == cb->qops_cap) {
        uint32_t cap = cb->qops_cap ? cb->qops_cap * 2 : 32;
        vkb_qop *n = realloc(cb->qops, cap * sizeof(*n));
        if (!n) {
            /* Cannot track it: a lost reset could make a later WAIT copy hang, so the command
             * buffer fails (out of host memory) and nothing is copied. */
            cb->broken = 1;
            if (!reset)
                for (uint32_t q = first; q < first + count && q < m->count; q++) __atomic_store_n(&m->mirrored[q], 0, __ATOMIC_RELEASE);
            return;
        }
        cb->qops = n;
        cb->qops_cap = cap;
    }
    cb->qops[cb->nqops++] = (vkb_qop){m, first, count, reset};
}

void vkb_query_cb_clear(vkb_cmdbuf *cb)
{
    cb->nqops = 0;
    if (cb->qops_cap > 4096) {
        free(cb->qops);
        cb->qops = NULL;
        cb->qops_cap = 0;
    }
}

static void ended(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query)
{
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    if (cb->recording) vkb_qvis_end(cb, queryPool, query);
    vkb_qmirror *m = mirror_of(cb->device, queryPool);
    if (m && m->gen && query < m->count) __atomic_add_fetch(&m->gen[query], 2, __ATOMIC_SEQ_CST); /* a new use: kept answers of the last are void */
    if (m && cb->recording && query < m->count) qop_add(cb, m, query, 1, 0);
}

static const VkMemoryBarrier xfer_xfer = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                                          VK_ACCESS_TRANSFER_WRITE_BIT};

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery,
                                                      uint32_t queryCount)
{
    vkb_wire_vkCmdResetQueryPool(commandBuffer, queryPool, firstQuery, queryCount);
    vkb_query_gpu_reset_note(queryPool); /* icd.c: this pool's reads keep the barrier */
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    if (cb->recording) vkb_qvis_reset(queryPool, firstQuery, queryCount);
    vkb_qmirror *m = mirror_of(cb->device, queryPool);
    if (m) {
        /* a reset that runs with a submit: when it has run is not known here, so this pool keeps no batched answers */
        __atomic_store_n(&m->gpu_reset, 1, __ATOMIC_SEQ_CST);
        for (uint32_t q = firstQuery; m->gen && q < m->count && q - firstQuery < queryCount; q++) __atomic_add_fetch(&m->gen[q], 2, __ATOMIC_SEQ_CST);
    }
    if (!m || !cb->recording || firstQuery >= m->count) return;
    uint32_t n = queryCount > m->count - firstQuery ? m->count - firstQuery : queryCount;
    /* After earlier writes of the mirror (earlier copies and fills of the same values). */
    vkb_wire_vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &xfer_xfer, 0, NULL,
                                  0, NULL);
    vkb_wire_vkCmdFillBuffer(commandBuffer, m->buf, m->off + (VkDeviceSize)firstQuery * 8, (VkDeviceSize)n * 8, 0xffffffffu); /* PENDING */
    qop_add(cb, m, firstQuery, n, 1);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdEndQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query)
{
    vkb_wire_vkCmdEndQuery(commandBuffer, queryPool, query);
    ended(commandBuffer, queryPool, query);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdEndQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query,
                                                          uint32_t index)
{
    vkb_wire_vkCmdEndQueryIndexedEXT(commandBuffer, queryPool, query, index);
    ended(commandBuffer, queryPool, query);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdWriteTimestamp(VkCommandBuffer commandBuffer, VkPipelineStageFlagBits pipelineStage,
                                                      VkQueryPool queryPool, uint32_t query)
{
    vkb_wire_vkCmdWriteTimestamp(commandBuffer, pipelineStage, queryPool, query);
    ended(commandBuffer, queryPool, query);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdWriteTimestamp2(VkCommandBuffer commandBuffer, VkPipelineStageFlags2 stage, VkQueryPool queryPool,
                                                       uint32_t query)
{
    vkb_wire_vkCmdWriteTimestamp2(commandBuffer, stage, queryPool, query);
    ended(commandBuffer, queryPool, query);
}

/* A secondary's queries are copied by the primary that executes it (each time it does). */
void vkb_query_cb_execute(vkb_cmdbuf *primary, const vkb_cmdbuf *secondary)
{
    if (!primary->recording) return;
    for (uint32_t i = 0; i < secondary->nqops; i++) {
        const vkb_qop *o = &secondary->qops[i];
        qop_add(primary, o->m, o->first, o->count, o->reset);
    }
}

static int item_cmp(const void *a, const void *b)
{
    const vkb_qop *x = a, *y = b;
    if (x->m != y->m) return (uintptr_t)x->m < (uintptr_t)y->m ? -1 : 1;
    return x->first < y->first ? -1 : x->first > y->first;
}

/* Appends the copies of the queries ended so far (and not reset again after) to a primary command
 * buffer that still records, outside any render pass, and forgets them: at vkEndCommandBuffer, and
 * with VKBRIDGE_QUERY_EARLY=1 also after each render pass that ended occlusion queries. */
static void flush_qops(vkb_cmdbuf *cb, int no_cmds)
{
    VkCommandBuffer commandBuffer = (VkCommandBuffer)cb;
    /* Queries ended and not reset again later in the command buffer: those are available at its
     * end (a WAIT copy of any other one could wait forever). Walk backwards collecting resets. */
    vkb_qop *items = malloc(cb->nqops * sizeof(*items));
    vkb_qop *resets = malloc(cb->nqops * sizeof(*resets));
    uint32_t ni = 0, nr = 0;
    if (!items || !resets) {
        for (uint32_t i = 0; i < cb->nqops; i++)
            if (!cb->qops[i].reset) __atomic_store_n(&cb->qops[i].m->mirrored[cb->qops[i].first], 0, __ATOMIC_RELEASE);
        goto out;
    }
    for (uint32_t i = cb->nqops; i-- > 0;) {
        const vkb_qop *o = &cb->qops[i];
        if (o->reset) {
            resets[nr++] = *o;
            continue;
        }
        int covered = 0;
        for (uint32_t j = 0; j < nr && !covered; j++)
            covered = resets[j].m == o->m && o->first >= resets[j].first && o->first - resets[j].first < resets[j].count;
        if (!covered) items[ni++] = *o;
    }
    if (!ni) goto out;
    VkQueueFlags fam = cb->family == UINT32_MAX ? 0 : family_flags(cb->device, cb->family);
    if (no_cmds || !(fam & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) || cb->broken || cb->stream.oom) {
        /* vkCmdCopyQueryPoolResults needs a graphics or compute queue; no_cmds: the command buffer ends inside a suspended
         * rendering, where nothing may follow (vkb_suspend_guard): the server answers these queries. */
        for (uint32_t i = 0; i < ni; i++) __atomic_store_n(&items[i].m->mirrored[items[i].first], 0, __ATOMIC_RELEASE);
        goto out;
    }
    qsort(items, ni, sizeof(*items), item_cmp);
    /* Runs of consecutive queries of one pool, duplicates dropped: items[i].count = run length. */
    uint32_t nrun = 0;
    for (uint32_t i = 0; i < ni; i++) {
        if (nrun && items[nrun - 1].m == items[i].m && items[i].first <= items[nrun - 1].first + items[nrun - 1].count) {
            uint32_t end = items[i].first + 1, cur = items[nrun - 1].first + items[nrun - 1].count;
            if (end > cur) items[nrun - 1].count = end - items[nrun - 1].first;
            continue;
        }
        items[nrun] = items[i];
        items[nrun].count = 1;
        nrun++;
    }
    /* Everything recorded before: the copy must not start before the queries' commands are done
     * (nor before a vkCmdResetQueryPool's fill of the same values).
     * A transfer-only barrier let Mali run it early: a compute pass timed 0.15 ms instead of 20 ms
     * (gpubench, tablet), the end timestamp read before it was written. */
    VkMemoryBarrier all = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    vkb_wire_vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &all, 0, NULL,
                                  0, NULL);
    /* Test hooks (host tests only), each leaving out a flush's copies, so its values stay PENDING:
     * VKBRIDGE_TEST_QUERY_LOSE_READY=1, the first flush (a command buffer's end, or with
     * VKBRIDGE_QUERY_EARLY=1 a render pass's end): an update lost on the way, as in Deep Rock
     * Galactic's stall on a Mali-G925 tablet (the GPU done, the server idle, the mirror never ready);
     * stuck_ask must end it. VKBRIDGE_TEST_QUERY_LOSE_VALUE=N, the Nth flush: its values reaching
     * the host late (issue #37). With a separate ready word that was a stale answer; now it can only
     * be a late one. */
    static int lose = -1, lose_value = -1;
    static uint32_t flushes;
    if (lose < 0) lose = getenv("VKBRIDGE_TEST_QUERY_LOSE_READY") && atoi(getenv("VKBRIDGE_TEST_QUERY_LOSE_READY")) == 1;
    if (lose_value < 0) lose_value = getenv("VKBRIDGE_TEST_QUERY_LOSE_VALUE") ? atoi(getenv("VKBRIDGE_TEST_QUERY_LOSE_VALUE")) : 0;
    int skip = lose && __atomic_exchange_n(&lose, 0, __ATOMIC_ACQ_REL);
    if (skip) VKB_WARN("query mirror: test: this command buffer's ready words are left out (VKBRIDGE_TEST_QUERY_LOSE_READY=1)");
    if (lose_value > 0 && __atomic_add_fetch(&flushes, 1, __ATOMIC_RELAXED) == (uint32_t)lose_value) {
        skip = 1;
        VKB_WARN("query mirror: test: this command buffer's values are left out (VKBRIDGE_TEST_QUERY_LOSE_VALUE)");
    }
    for (uint32_t i = 0; i < nrun && !skip; i++)
        vkb_wire_vkCmdCopyQueryPoolResults(commandBuffer, items[i].m->pool, items[i].first, items[i].count, items[i].m->buf,
                                           items[i].m->off + (VkDeviceSize)items[i].first * 8, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    VkMemoryBarrier host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkb_wire_vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
    for (uint32_t i = 0; i < nrun; i++)
        for (uint32_t q = items[i].first; q < items[i].first + items[i].count; q++)
            __atomic_store_n(&items[i].m->mirrored[q], 1, __ATOMIC_RELEASE);
out:
    free(items);
    free(resets);
    vkb_query_cb_clear(cb);
}

/* A command buffer that ends inside a suspended dynamic rendering (vkd3d-proton 3.x on every tiler: Arm, Qualcomm, PowerVR,
 * Mesa's; a list closed inside a pass ends with the SUSPENDING part and its resume comes in the next command buffer): the
 * specification allows no action or synchronization command between a suspended part and its resume, so the mirrors
 * append nothing there (their barrier + query copy, the event fill); those queries and events are answered by the server
 * instead (what VKBRIDGE_QUERY_MIRROR_VKD3D_OFF does for a whole process). Until 11-20 the copies went in anyway, in the
 * default build, on every DX12 game on Mali. VKBRIDGE_SUSPEND_GUARD=0 (guest): appended as before (A/B, tests). */
int vkb_suspend_guard(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_SUSPEND_GUARD");
        v = !(e && *e && !strcmp(e, "0"));
        if (!v) VKB_INFO("suspend guard off (VKBRIDGE_SUSPEND_GUARD=0): the mirrors' commands follow a suspended rendering");
    }
    return v;
}

/* counts and says (1st, 2nd, 4th, ... time) a command buffer whose mirror commands were left out for that reason */
void vkb_suspend_guard_note(const char *what, uint32_t n)
{
    static uint64_t times;
    uint64_t t = __atomic_add_fetch(&times, 1, __ATOMIC_RELAXED);
    if ((t & (t - 1)) == 0)
        VKB_INFO("suspend guard: %llu time(s) a command buffer ended inside a suspended rendering with mirrored work (now %u %s): "
                 "answered by the server, nothing appended after the suspended part", (unsigned long long)t, n, what);
}

/* Called by vkEndCommandBuffer while the command buffer still records. */
void vkb_query_cb_end(vkb_cmdbuf *cb)
{
    if (!cb->nqops) return;
    if (cb->level != VK_COMMAND_BUFFER_LEVEL_PRIMARY) return; /* kept for vkCmdExecuteCommands */
    int susp = cb->rendering_suspends && vkb_suspend_guard();
    if (susp) vkb_suspend_guard_note("query operation(s)", cb->nqops);
    flush_qops(cb, susp);
}

/* ------------------------------------------------------------------ early copies (lite mode)
 *
 * Stray (UE4, D3D11 through DXVK, Mali-G925 tablet 2026-10-26): the render thread waits for last frame's
 * occlusion results (UE4's GetQueryData spins on GetData with a timeout read from
 * QueryPerformanceCounter, the clock_gettime in its profile). From the mirror a result is ready
 * only when the whole command buffer that ended it is done, since the copy sits at its end, and
 * DXVK records about a frame per command buffer: the thread waited for the GPU's whole frame
 * (14.0 fps, GPU 47% busy, the thread 98% of a core). With the mirror off the server answers from
 * the driver, which has a query once its render pass is done: 15.2 fps, the thread 43% of a core.
 *
 * VKBRIDGE_QUERY_EARLY=1 (guest env, off by default) copies a primary's ended queries right after
 * each render pass that ended an occlusion query (vkCmdEndRenderPass[2], vkCmdEndRendering[2]),
 * with the same barriers as at the end: results are ready when that pass is done. Not after a
 * dynamic rendering that suspends (nothing may come between it and its resume). Timestamps alone
 * still wait for the end. Costs per such pass one barrier from all earlier work and the copies:
 * on a tiler that keeps the next pass's vertex work from overlapping this pass's fragment work if
 * the driver serializes on it (to be measured on the device). */
static int early_mode(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_QUERY_EARLY");
        v = e && *e && strcmp(e, "0") != 0;
        if (v) VKB_INFO("query mirror: occlusion results copied after each render pass that ended one (VKBRIDGE_QUERY_EARLY=1)");
    }
    return v;
}

static void pass_ended(VkCommandBuffer commandBuffer)
{
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    if (!cb->nqops || !cb->recording || cb->level != VK_COMMAND_BUFFER_LEVEL_PRIMARY || !early_mode()) return;
    int occ = 0;
    for (uint32_t i = 0; i < cb->nqops && !occ; i++) occ = !cb->qops[i].reset && cb->qops[i].m->type == VK_QUERY_TYPE_OCCLUSION;
    if (occ) flush_qops(cb, 0);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdEndRenderPass(VkCommandBuffer commandBuffer)
{
    vkb_wire_vkCmdEndRenderPass(commandBuffer);
    pass_ended(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdEndRenderPass2(VkCommandBuffer commandBuffer, const VkSubpassEndInfo *pSubpassEndInfo)
{
    vkb_wire_vkCmdEndRenderPass2(commandBuffer, pSubpassEndInfo);
    pass_ended(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdBeginRendering(VkCommandBuffer commandBuffer, const VkRenderingInfo *pRenderingInfo)
{
    vkb_wire_vkCmdBeginRendering(commandBuffer, pRenderingInfo);
    vkb_cb(commandBuffer)->rendering_suspends = pRenderingInfo && (pRenderingInfo->flags & VK_RENDERING_SUSPENDING_BIT);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdEndRendering(VkCommandBuffer commandBuffer)
{
    vkb_wire_vkCmdEndRendering(commandBuffer);
    if (!vkb_cb(commandBuffer)->rendering_suspends) pass_ended(commandBuffer);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdEndRendering2KHR(VkCommandBuffer commandBuffer, const VkRenderingEndInfoKHR *pRenderingEndInfo)
{
    vkb_wire_vkCmdEndRendering2KHR(commandBuffer, pRenderingEndInfo);
    if (!vkb_cb(commandBuffer)->rendering_suspends) pass_ended(commandBuffer);
}

/* ------------------------------------------------------------------ results */

/* Why the last vkb_query_results call said "ask the server" (the first few are logged by the
 * caller: on the tablet DRG still made ~5,400 query round trips a second with the mirror on). */
static __thread const char *why_wire;
static __thread int why_idx; /* index into why_short (the counted line below) */

/* ------------------------------------------------------------------ counted reads
 * One line per window (VKBRIDGE_QUERY_STATS seconds, default 10; 0 = off) at the client's default
 * log level (vkb_log_info_always), and one when a device ends, for the whole process:
 *   query reads over 10.0s: N (from the mirror M, answered here H, to the server S = R a second,
 *   waiting W ms, max_us X; why: <reason> n, ...)
 * "answered here" = icd.c's quiet window (a not-ready poll repeated within 1 ms, no round trip).
 * A player's upload (30 fps flat, stutter clusters with cause=other) could not say whether query
 * round trips held the render thread: the per-read WARN line in icd.c stops after 20, and the
 * 'waits over' lines are per thread, only above 1 % of a window, and do not say why.
 * Cost: a relaxed atomic add per read; the clock is read on every server read (which costs a round
 * trip anyway) and on every 256th mirror / quiet answer. */
enum { WHY_STATUS, WHY_DISABLED, WHY_NOPOOL, WHY_RANGE, WHY_SIZE, WHY_NOTMIRRORED, WHY_WAIT, WHY_NRWIRE, WHY_STUCK, WHY_LATE, WHY_N };
static const char *const why_short[WHY_N] = {"status flag", "mirror off",          "pool not mirrored", "range",
                                            "size",        "query not mirrored",  "WAIT not ready",    "not-ready wire",
                                            "stuck",       "late probe"};
#define WHY(i, text) (why_idx = (i), why_wire = (text))
#define QSTAT_LINES 720 /* 2 h of 10 s windows, then the last line says so */
static struct {
    uint64_t start_ns, mirror, here, server, wait_ns, max_ns, why[WHY_N];
    uint32_t lines, ticks;
    int busy;
} qs;
static int qstat_period = -1; /* seconds; 0 off */

static uint64_t qs_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* At exit: the last window of an app that never destroys its device (many games just exit). */
static void qstat_exit(void) { qstat_line(qs_now_ns(), 2); }

static int qstat_on(void)
{
    if (__atomic_load_n(&qstat_period, __ATOMIC_ACQUIRE) < 0) {
        static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&once);
        if (qstat_period < 0) {
            const char *e = getenv("VKBRIDGE_QUERY_STATS");
            int v = e && *e ? atoi(e) : 10;
            if (v > 0) atexit(qstat_exit);
            __atomic_store_n(&qstat_period, v < 0 ? 0 : v, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&once);
    }
    return qstat_period > 0;
}

/* Writes the window's line (and starts the next) when it is over, or at once when end is set (1 a device ends, 2 the process). */
static void qstat_line(uint64_t now, int end)
{
    uint64_t start = __atomic_load_n(&qs.start_ns, __ATOMIC_RELAXED);
    if (!start) {
        __atomic_compare_exchange_n(&qs.start_ns, &start, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        if (!end) return;
        start = __atomic_load_n(&qs.start_ns, __ATOMIC_RELAXED);
    }
    if (!end && now - start < (uint64_t)qstat_period * 1000000000ull) return;
    if (__atomic_exchange_n(&qs.busy, 1, __ATOMIC_ACQUIRE)) return; /* another thread writes it */
    start = __atomic_load_n(&qs.start_ns, __ATOMIC_RELAXED);
    uint64_t mi = __atomic_exchange_n(&qs.mirror, 0, __ATOMIC_RELAXED), he = __atomic_exchange_n(&qs.here, 0, __ATOMIC_RELAXED);
    uint64_t sv = __atomic_exchange_n(&qs.server, 0, __ATOMIC_RELAXED), wn = __atomic_exchange_n(&qs.wait_ns, 0, __ATOMIC_RELAXED);
    uint64_t mx = __atomic_exchange_n(&qs.max_ns, 0, __ATOMIC_RELAXED), why[WHY_N];
    for (int i = 0; i < WHY_N; i++) why[i] = __atomic_exchange_n(&qs.why[i], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&qs.start_ns, now, __ATOMIC_RELAXED);
    double secs = now > start ? (now - start) / 1e9 : 0;
    if (mi + he + sv && qs.lines < QSTAT_LINES) {
        char line[768];
        int o = snprintf(line, sizeof(line),
                         "query reads over %.1fs%s: %llu (from the mirror %llu, answered here %llu, to the server %llu = %.1f a second, "
                         "waiting %.1f ms, max_us %llu",
                         secs, end == 2 ? " (process end)" : end ? " (device end)" : "", (unsigned long long)(mi + he + sv), (unsigned long long)mi, (unsigned long long)he,
                         (unsigned long long)sv, secs > 0 ? sv / secs : 0.0, wn / 1e6, (unsigned long long)(mx / 1000));
        const char *sep = "; why: ";
        for (int i = 0; i < WHY_N && o < (int)sizeof(line) - 48; i++)
            if (why[i]) {
                o += snprintf(line + o, sizeof(line) - (size_t)o, "%s%s %llu", sep, why_short[i], (unsigned long long)why[i]);
                sep = ", ";
            }
        if (o < (int)sizeof(line) - 2) o += snprintf(line + o, sizeof(line) - (size_t)o, ")");
        if (++qs.lines == QSTAT_LINES && o < (int)sizeof(line) - 64)
            snprintf(line + o, sizeof(line) - (size_t)o, " (the last of %u query lines for this process)", QSTAT_LINES);
        vkb_log_info_always("%s", line);
    }
    __atomic_store_n(&qs.busy, 0, __ATOMIC_RELEASE);
}

/* A read the mirror answered (from vkb_query_results) or the client answered (icd.c's quiet window). */
static void qstat_local(uint64_t *ctr)
{
    if (!qstat_on()) return;
    __atomic_add_fetch(ctr, 1, __ATOMIC_RELAXED);
    if ((__atomic_add_fetch(&qs.ticks, 1, __ATOMIC_RELAXED) & 255u) == 0) qstat_line(qs_now_ns(), 0);
}

void vkb_query_stat_here(void) { qstat_local(&qs.here); }

/* A read sent to the server: ns = the round trip; the reason is this thread's last vkb_query_results answer. */
void vkb_query_stat_server(uint64_t ns)
{
    if (!qstat_on()) return;
    int i = why_idx >= 0 && why_idx < WHY_N ? why_idx : WHY_STATUS;
    __atomic_add_fetch(&qs.server, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&qs.why[i], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&qs.wait_ns, ns, __ATOMIC_RELAXED);
    uint64_t mx = __atomic_load_n(&qs.max_ns, __ATOMIC_RELAXED);
    while (ns > mx && !__atomic_compare_exchange_n(&qs.max_ns, &mx, ns, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    qstat_line(qs_now_ns(), 0);
}

uint64_t vkb_query_stat_clock(void) { return qstat_on() ? qs_now_ns() : 0; }

/* VKBRIDGE_QUERY_NOTREADY_WIRE=1 (guest env, off by default; an A/B arm for the early copies):
 * a query the mirror has not got yet is asked of the server, whose driver has it once its render
 * pass is done; icd.c's 1 ms quiet window then answers repeated polls of it. */
static int notready_wire(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_QUERY_NOTREADY_WIRE");
        v = e && *e && strcmp(e, "0") != 0;
    }
    return v;
}
const char *vkb_query_why_wire(void) { return why_wire ? why_wire : "?"; }

/* ------------------------------------------------------------------ stuck queries
 *
 * Deep Rock Galactic on a Mali-G925 tablet (2026-10-27, rc7 and rc9, 5 of 6 Space Rig loads): UE4's
 * render thread spun at 100% of a core for minutes in this file's not-ready answer (61% of its
 * samples), with no syscalls, every DXVK thread idle, the server idle and no bridge call pending,
 * until UE4 gave up ("GameThread timed out waiting for RenderThread after 120.00 secs"). The GPU
 * had the query; the mirror's ready word was never set. With VKBRIDGE_QUERY_MIRROR=0 every load
 * passed. Whatever leaves a value PENDING (an update lost on the way, a query ended where no copy
 * follows it - a multiview pass ends N queries per vkCmdEndQuery and only the first is copied),
 * the mirror must not say "not ready" forever: no call of the app's ever reaches the
 * server again to notice.
 *
 * So a query the mirror has answered "not ready" for VKBRIDGE_QUERY_STUCK_MS (default 200; 0 =
 * never) in a row is asked of the server once. A pool in which that found a result (a "late" pool: the
 * mirror's copy sits at the end of the command buffer, the driver has the result when the render pass
 * is done, so on a slow frame the mirror is late by the rest of it) asks after LATE_MS for its other
 * queries too: Sifu (UE4, a player log) stalled 0.2-1.7 s once per query, 128 times in one pool. If the driver has it, the query leaves the mirror
 * (answered by the server, the authority, until its next reset or copy mirrors it again) and the
 * case is logged; if not, the count starts over. The normal case is untouched: a result reaches
 * the mirror at most a GPU frame after its submit (Stray at 14 fps: ~70 ms; lite_bench: 24 ms),
 * and a poll that sees it ready costs no round trip, as before. The clock is read on the first 64
 * not-ready answers of a run and then every 64th, so a tight spin pays almost nothing for it. */
#define LATE_MS 2
/* The late probe (2026-11-10, Bright Memory: Infinite on the S10+, INT48): whether a pool got marked late hung on one frame. A
 * load frame of >= 200 ms right after the level load let a query sit not ready in the mirror for the stuck time while the
 * driver had it; then the server answered for the rest of the session (render thread 63% of a core, 21.4-22.5 fps). Without
 * such a frame (fast create and the BC_FAST converters shortened the load frames: 5 of 5 runs with fast create on) the mirror
 * answered all session, each result only at the end of DXVK's command buffer, 2-26 ms after the driver had it, and UE4's
 * render thread spun at 94% of a core (20.6-21.2 fps); the same in older PERF rounds without fast create (20.7-21.4 vs
 * 21.7-24.4 fps). So a pool not yet late is also probed: a query not ready in the mirror for PROBE_MS is asked of the server
 * once, at most once per PROBE_GAP_MS a pool (<= 20 round trips a second a pool, only while a thread spins on a not-ready
 * query). The server having it marks the pool late, as the 200 ms rule does; the server not having it changes nothing (the
 * query's own 200 ms count goes on). VKBRIDGE_QUERY_LATE_PROBE_MS=0 turns the probe off (the old rule alone). */
#define PROBE_GAP_MS 50
#define PROBE_MS_DEFAULT 4

/* the value without a line; *guest 1 when the guest's environment set it (the client's own switch only) */
uint32_t vkb_query_late_probe_setting(int *guest)
{
    const char *e = getenv("VKBRIDGE_QUERY_LATE_PROBE_MS");
    *guest = e && *e;
    int v = *guest ? atoi(e) : PROBE_MS_DEFAULT;
    return v < 0 ? 0 : (uint32_t)v;
}

static uint32_t probe_ms(void)
{
    static int v = -2;
    if (v == -2) {
        int guest;
        v = (int)vkb_query_late_probe_setting(&guest);
        if (!v) VKB_INFO("query mirror: late probe off (VKBRIDGE_QUERY_LATE_PROBE_MS=0): a pool is found late only by the stuck time");
    }
    return (uint32_t)v;
}

static uint32_t stuck_ms(void)
{
    static int v = -2;
    if (v == -2) {
        const char *e = getenv("VKBRIDGE_QUERY_STUCK_MS");
        v = e && *e ? atoi(e) : 200;
        if (v < 0) v = 0;
    }
    return (uint32_t)v;
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

/* The query this thread's last vkb_query_results sent to the server as stuck (vkb_query_wire_answer). */
static __thread struct {
    vkb_qmirror *m;
    VkQueryPool pool;
    uint32_t first, count, ms;
    int detect; /* the pool was not late yet: this ask decides whether it is (the late probe or the stuck time) */
} stuck_probe;

/* icd.c: 1 when this thread's read about to go to the server is the mirror's lateness check of a pool not yet late. That read
 * keeps the flush and the order barrier (VKBRIDGE_QUERY_NOBARRIER leaves it as it was), so its "not ready on the server either"
 * covers every request queued before it, as when the late probe was built (Bright Memory, INT48): a barrier-free check could
 * find the driver not done only because the server had not yet run the app's submit, and leave the pool unmarked. At most one
 * such read per PROBE_GAP_MS a pool plus one per stuck time a query, so the barrier costs nothing measurable here. */
int vkb_query_detect_ask(VkQueryPool pool, uint32_t first, uint32_t count)
{
    return stuck_probe.m && stuck_probe.detect && stuck_probe.pool == pool && stuck_probe.first == first && stuck_probe.count == count;
}

/* One not-ready answer for query q: 1 when it has been not ready long enough to ask the server (the stuck time, or LATE_MS in a
 * late pool), 2 for the late probe of a pool not yet late; 0 = answer from the mirror. */
static int stuck_ask(vkb_qmirror *m, uint32_t q, uint32_t *held)
{
    uint32_t limit = stuck_ms();
    if (!limit) return 0;
    /* A pool already found late: its other queries are late the same way (the copy waits for the end of the command buffer,
     * the driver has the result when the render pass is done), so ask after LATE_MS, not 200 (Sifu, 128 stalls of 0.2-1.7 s). */
    int late = __atomic_load_n(&m->late, __ATOMIC_RELAXED);
    if (late && limit > LATE_MS) limit = LATE_MS;
    uint32_t n = __atomic_add_fetch(&m->nr_polls[q], 1, __ATOMIC_RELAXED);
    if (n == 1) {
        __atomic_store_n(&m->nr_since[q], now_ms(), __ATOMIC_RELAXED);
        return 0;
    }
    if (!late && n > 64 && (n & 63)) return 0;
    uint32_t now = now_ms();
    uint32_t t = now - __atomic_load_n(&m->nr_since[q], __ATOMIC_RELAXED);
    if (t < limit) {
        /* The late probe (above): one ask of the server, the query's run of not-ready answers kept. */
        uint32_t pm = probe_ms();
        if (late || !pm || t < pm) return 0;
        uint32_t last = __atomic_load_n(&m->probe_at, __ATOMIC_RELAXED);
        if (last && now - last < PROBE_GAP_MS) return 0;
        if (!__atomic_compare_exchange_n(&m->probe_at, &last, now ? now : 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return 0;
        *held = t;
        return 2;
    }
    /* Start over: if the server says not ready either, the next question comes a period later. */
    __atomic_store_n(&m->nr_polls[q], 0, __ATOMIC_RELAXED);
    *held = t;
    return 1;
}

static uint32_t stuck_found; /* queries the server had while the mirror said not ready (logged) */

/* icd.c, after a vkGetQueryPoolResults that went to the server. */
void vkb_query_wire_answer(vkb_device *d, VkQueryPool pool, uint32_t first, uint32_t count, VkResult r)
{
    (void)d;
    vkb_qmirror *m = stuck_probe.m;
    if (!m || stuck_probe.pool != pool || stuck_probe.first != first || stuck_probe.count != count) return;
    stuck_probe.m = NULL;
    if (r != VK_SUCCESS) {
        VKB_ONCE(VKB_LOG_INFO, "query mirror: a query not ready for %u ms is not ready on the server either (logged once)", stuck_probe.ms);
        return;
    }
    for (uint32_t q = first; q < first + count && q < m->count; q++) __atomic_store_n(&m->mirrored[q], 0, __ATOMIC_RELEASE);
    if (!__atomic_exchange_n(&m->late, 1, __ATOMIC_RELAXED)) {
        VKB_INFO("query mirror: pool %llx is late (the GPU had a result %u ms before the mirror): its not-ready queries are asked of the "
                 "server after %d ms from now on", (unsigned long long)(uintptr_t)pool, stuck_probe.ms, LATE_MS);
        static int told_off;
        if (!batch_on() && !__atomic_exchange_n(&told_off, 1, __ATOMIC_RELAXED))
            vkb_log_info_always("query batch: off (VKBRIDGE_QUERY_BATCH=0 or this game's row): late pools are read one query at a time");
    }
    uint32_t n = __atomic_add_fetch(&stuck_found, 1, __ATOMIC_RELAXED);
    if (n <= 5 || (n & (n - 1)) == 0)
        VKB_WARN("query mirror: query %u+%u of pool %llx was not ready in the mirror for %u ms but done on the GPU; answered by the "
                 "server until it is reset (%u so far)",
                 first, count, (unsigned long long)(uintptr_t)pool, stuck_probe.ms, n);
}

/* ------------------------------------------------------------------ batched reads of late pools
 *
 * A UE4 game through DXVK (a player log, 2026-11-13), the minutes it was CPU-bound: in a pool found late
 * (above) UE4's render thread asked the server for each occlusion result, one query per round trip: 24-43k vkGetQueryPoolResults
 * round trips per 10 s on that thread, ~52 us each, 0.9-2.5 s of every 10 s blocked, about 7 ms a frame on the thread that bounds it.
 * The queries it reads one after the other were ended in the same passes and are mostly done on the GPU at the same time.
 *
 * So a read of a late pool that goes to the server (no WAIT, PARTIAL or STATUS flag; up to 16 queries) reads the whole 256-query
 * block holding it instead, with availability: the app's own answer is built from it as the driver writes one (a value only for
 * an available query, its availability word, 32-bit values cut as the mirror cuts them). Every OTHER available query r of the block
 * is kept, and answers r's later reads with no round trip, only while it is the answer for r's current use:
 *   - r's last host reset (icd.c's note of its seq, an upper bound) had run on the server when it read r: the seq had run before the
 *     read was sent, or the read itself carried a barrier at or past it. A reset still queued on the client, or queued but not yet
 *     run there, leaves the server answering for the use before it: such an answer is not kept;
 *   - nothing touched r since: no host reset in flight when the read was sent (gen even), and gen unchanged when an answer is used
 *     (a host reset, an end or a vkCmdResetQueryPool recorded after the read changes it);
 *   - the pool was never reset on the GPU (when such a reset runs is not known on the client), and r was host-reset at least once.
 * No new command, no thread, nothing on the GPU: the server runs the same vkGetQueryPoolResults over more queries (a reply of 4 KB).
 * Memory: 4 bytes per query of every mirrored pool (gen), 12 more per query once a pool reads in a batch.
 * On by default (batch_on; was a lead until  12-10): VKBRIDGE_QUERY_BATCH=0 or the game's row :0 turns it off; off, no gen array is
 * kept and reads go one query at a time as before. One line per 10 s with batched reads: reads, answers kept, reads answered from them, answers
 * not kept by the reset rule / by a reset since. Test hooks (host tests only): VKBRIDGE_TEST_QUERY_BATCH_NOGEN=1 leaves the gen
 * check out, VKBRIDGE_TEST_QUERY_BATCH_NORESET=1 the reset rule, VKBRIDGE_TEST_QUERY_BATCH_HOLD_MS=N holds each batched read N ms
 * between the server's answer and keeping it: the tests show they catch what each guards. */
#define BATCH_BLOCK 256u
#define BATCH_MAX_ASK 16u

/* VKBRIDGE_QUERY_BATCH in the guest wins (=0: the kill switch); else this game's entry in VKBRIDGE_QUERY_BATCH_GAMES=<app id>:1|0,...
 * (the app's per-game row, sent for every game of the session); else ON, for every game ( 12-10:  G925 ABBAs Ghostrunner
 * 26.15 -> 36.05 fps = +37.9 %, query round trips 75k -> 12k per 10 s; Stray DX11 -0.6 % and RE2 DX11 +0.4 % = noise where GPU-bound) */
static int batch_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_QUERY_BATCH");
        if (e && *e) {
            v = !strcmp(e, "1");
        } else {
            const char *id = getenv("SteamAppId");
            int g = vkb_game_choice(getenv("VKBRIDGE_QUERY_BATCH_GAMES"), id);
            v = g != 0; /* not listed: on (the default) */
            if (g >= 0)
                vkb_log_info_always("query batch: this game's row says %s (VKBRIDGE_QUERY_BATCH_GAMES, SteamAppId %s)", v ? "on" : "off", id);
        }
    }
    return v;
}

static int test_hook(const char *name)
{
    const char *e = getenv(name);
    return e && *e && strcmp(e, "0") != 0;
}

static struct {
    int nogen, noreset, hold_ms, init;
} bhook;

static void bhook_init(void)
{
    if (__atomic_load_n(&bhook.init, __ATOMIC_ACQUIRE)) return;
    bhook.nogen = test_hook("VKBRIDGE_TEST_QUERY_BATCH_NOGEN");
    bhook.noreset = test_hook("VKBRIDGE_TEST_QUERY_BATCH_NORESET");
    const char *h = getenv("VKBRIDGE_TEST_QUERY_BATCH_HOLD_MS");
    bhook.hold_ms = h && *h ? atoi(h) : 0;
    if (bhook.nogen) VKB_WARN("query batch: test: VKBRIDGE_TEST_QUERY_BATCH_NOGEN=1: kept answers are used even after the query's reset");
    if (bhook.noreset) VKB_WARN("query batch: test: VKBRIDGE_TEST_QUERY_BATCH_NORESET=1: answers kept whether or not the reset had run");
    if (bhook.hold_ms > 0) VKB_WARN("query batch: test: each batched read held %d ms before its answers are kept", bhook.hold_ms);
    __atomic_store_n(&bhook.init, 1, __ATOMIC_RELEASE);
}

/* counters (relaxed atomics): this window's and the run's */
enum { BS_READS, BS_KEPT, BS_USED, BS_RULE, BS_TOUCHED, BS_N };
static uint64_t bstat[BS_N], btotal[BS_N];
static uint32_t bstat_at;

static void bstat_add(int i, uint64_t n)
{
    if (!n) return;
    __atomic_add_fetch(&bstat[i], n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&btotal[i], n, __ATOMIC_RELAXED);
}

static void bstat_line(void)
{
    uint32_t now = now_ms(), at = __atomic_load_n(&bstat_at, __ATOMIC_RELAXED);
    if (!at) {
        if (__atomic_compare_exchange_n(&bstat_at, &at, now ? now : 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            vkb_log_info_always("query batch: on: a late pool's server read brings every ready query of its %u-query block; an answer kept is used "
                     "only while its query is not reset or ended again and only if its last reset had run on the server "
                     "(VKBRIDGE_QUERY_BATCH=1; off by default)", BATCH_BLOCK);
        return;
    }
    if (now - at < 10000 || !__atomic_compare_exchange_n(&bstat_at, &at, now ? now : 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    uint64_t v[BS_N];
    for (int i = 0; i < BS_N; i++) v[i] = __atomic_exchange_n(&bstat[i], 0, __ATOMIC_RELAXED);
    vkb_log_info_always("query batch: %.1fs: %llu late-pool reads batched, %llu answers kept, %llu reads answered from them, not kept: %llu "
             "(reset not run on the server yet) %llu (query reset or ended since)",
             (now - at) / 1000.0, (unsigned long long)v[BS_READS], (unsigned long long)v[BS_KEPT], (unsigned long long)v[BS_USED],
             (unsigned long long)v[BS_RULE], (unsigned long long)v[BS_TOUCHED]);
}

static vkb_qkept *kept_of(vkb_qmirror *m, int make)
{
    vkb_qkept *k = __atomic_load_n(&m->kept, __ATOMIC_ACQUIRE);
    if (k || !make) return k;
    k = calloc(1, sizeof(*k));
    if (!k || !(k->val = calloc(m->count, 8)) || !(k->gen = calloc(m->count, 4))) {
        if (k) {
            free(k->val);
            free(k);
        }
        return NULL;
    }
    pthread_mutex_init(&k->lock, NULL);
    vkb_qkept *none = NULL;
    if (!__atomic_compare_exchange_n(&m->kept, &none, k, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pthread_mutex_destroy(&k->lock);
        free(k->val);
        free(k->gen);
        free(k);
        return none;
    }
    return k;
}

/* vkb_query_results: [first, first+count) of a late pool answered when each query is ready in the mirror or kept from a batched
 * read; 1 = answered (all available). */
static int batch_answer(vkb_qmirror *m, uint32_t first, uint32_t count, void *data, VkDeviceSize stride, VkQueryResultFlags flags,
                        VkResult *result)
{
    vkb_qkept *k = kept_of(m, 0);
    if (!k || __atomic_load_n(&m->gpu_reset, __ATOMIC_SEQ_CST)) return 0;
    uint64_t vals[BATCH_MAX_ASK];
    if (count > BATCH_MAX_ASK) return 0;
    uint32_t used = 0;
    pthread_mutex_lock(&k->lock);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t q = first + i;
        uint64_t v = __atomic_load_n(&m->value[q], __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&m->mirrored[q], __ATOMIC_ACQUIRE) && v != PENDING) {
            vals[i] = v;
            continue;
        }
        uint32_t g = __atomic_load_n(&m->gen[q], __ATOMIC_SEQ_CST), kg = k->gen[q];
        if (!kg || (kg != g && !bhook.nogen)) {
            pthread_mutex_unlock(&k->lock);
            return 0;
        }
        vals[i] = k->val[q];
        used++;
    }
    pthread_mutex_unlock(&k->lock);
    if (!used) return 0; /* the mirror's own answer, as before */
    int b64 = (flags & VK_QUERY_RESULT_64_BIT) != 0, avail = (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *out = (uint8_t *)data + (size_t)i * stride;
        if (__atomic_load_n(&m->nr_polls[first + i], __ATOMIC_RELAXED)) __atomic_store_n(&m->nr_polls[first + i], 0, __ATOMIC_RELAXED);
        if (b64) {
            uint64_t a[2] = {vals[i], 1};
            memcpy(out, a, avail ? 16 : 8);
        } else {
            uint32_t a[2] = {(uint32_t)vals[i], 1};
            memcpy(out, a, avail ? 8 : 4);
        }
    }
    bstat_add(BS_USED, used);
    *result = VK_SUCCESS;
    return 1;
}

/* icd.c, for a read about to go to the server (query_poll_free already ran: this is that next call). 1 = sent batched, *result
 * and the app's data set as the driver's own read would; 0 = send the app's read as it is. */
int vkb_query_batch_read(vkb_device *d, VkQueryPool pool, uint32_t first, uint32_t count, size_t size, void *data, VkDeviceSize stride,
                         VkQueryResultFlags flags, VkResult *result)
{
    if (!batch_on()) return 0;
    vkb_qmirror *m = mirror_of(d, pool);
    if (!m || !__atomic_load_n(&m->late, __ATOMIC_RELAXED) || __atomic_load_n(&m->gpu_reset, __ATOMIC_SEQ_CST)) return 0;
    if (flags & ~(VkQueryResultFlags)(VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)) return 0;
    if (!count || count > BATCH_MAX_ASK || first >= m->count || count > m->count - first) return 0;
    int b64 = (flags & VK_QUERY_RESULT_64_BIT) != 0, avail = (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0;
    /* a 32-bit timestamp may saturate in the driver where a cut 64-bit one wraps: the app's read as it is */
    if (!b64 && m->type != VK_QUERY_TYPE_OCCLUSION) return 0;
    size_t elem = (b64 ? 8 : 4) * (avail ? 2 : 1);
    if ((count - 1) * stride + elem > size) return 0;
    bhook_init();
    vkb_qkept *k = kept_of(m, 1);
    if (!k) return 0;
    /* the block holding the asked queries (and them, if they cross its end) */
    uint32_t blo = first & ~(BATCH_BLOCK - 1), bhi = blo + BATCH_BLOCK;
    if (bhi < first + count) bhi = first + count;
    if (bhi > m->count) bhi = m->count;
    uint32_t bn = bhi - blo;
    uint32_t g0[BATCH_BLOCK + BATCH_MAX_ASK];
    uint64_t rs[BATCH_BLOCK + BATCH_MAX_ASK];
    uint8_t want[BATCH_BLOCK + BATCH_MAX_ASK], ran[BATCH_BLOCK + BATCH_MAX_ASK];
    /* gen first, then the reset notes: a gen seen even after a reset was taken after that reset's note (vkb_ep_vkResetQueryPool) */
    for (uint32_t i = 0; i < bn; i++) g0[i] = __atomic_load_n(&m->gen[blo + i], __ATOMIC_SEQ_CST);
    if (!vkb_query_reset_seqs(pool, blo, bn, rs)) {
        static int told;
        if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
            vkb_log_info_always("query batch: off: host resets are not noted (VKBRIDGE_QUERY_NOBARRIER=0); late pools are read one query at a time");
        return 0;
    }
    /* The range read: the asked queries and the run of their neighbours in the block that the server certainly has initialized
     * (reading a query never reset is not allowed): host-reset before (gen >= 2) and not a first reset still on its way (gen 1, or
     * gen 2 = reset once, never ended, with its reset not yet seen run). Never-used queries of a big pool (DXVK's 16384) stay out. */
#define READABLE(i) (g0[i] >= 2 && !(g0[i] == 2 && !vkb_async_ran(rs[i])))
    uint32_t a0 = first - blo, a1 = first + count - blo, s = a0, e = a1;
    while (s > 0 && READABLE(s - 1)) s--;
    while (e < bn && READABLE(e)) e++;
#undef READABLE
    uint32_t lo = blo + s, n = e - s;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t q = lo + i, j = s + i;
        int asked = j >= a0 && j < a1;
        int have = __atomic_load_n(&m->mirrored[q], __ATOMIC_ACQUIRE) && __atomic_load_n(&m->value[q], __ATOMIC_ACQUIRE) != PENDING;
        g0[i] = g0[j];
        rs[i] = rs[j];
        want[i] = !asked && !have && g0[i] >= 2 && !(g0[i] & 1) && rs[i];
        ran[i] = want[i] && vkb_async_ran(rs[i]);
    }
    uint64_t tmp[2 * (BATCH_BLOCK + BATCH_MAX_ASK)];
    VkResult wr = vkb_wire_vkGetQueryPoolResults((VkDevice)d, pool, lo, n, (size_t)n * 16, tmp, 16,
                                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    uint64_t barrier = vkb_call_last_barrier();
    if (wr != VK_SUCCESS && wr != VK_NOT_READY) return 0; /* the app's own read then says what is wrong */
    /* the app's answer, as the driver writes one without WAIT and PARTIAL: values of available queries only */
    int all = 1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t j = first + i - lo;
        uint64_t v = tmp[2 * j], a = tmp[2 * j + 1] != 0;
        uint8_t *out = (uint8_t *)data + (size_t)i * stride;
        all &= (int)a;
        if (b64) {
            if (a) memcpy(out, &v, 8);
            if (avail) memcpy(out + 8, &a, 8);
        } else {
            uint32_t v32 = (uint32_t)v, a32 = (uint32_t)a;
            if (a) memcpy(out, &v32, 4);
            if (avail) memcpy(out + 4, &a32, 4);
        }
    }
    *result = all ? VK_SUCCESS : VK_NOT_READY;
    if (bhook.hold_ms > 0) {
        VKB_WARN("query batch: test: held %d ms (pool %llx, %u+%u)", bhook.hold_ms, (unsigned long long)(uintptr_t)pool, lo, n);
        struct timespec ts = {bhook.hold_ms / 1000, (long)(bhook.hold_ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    }
    uint64_t kept = 0, rule = 0, touched = 0;
    pthread_mutex_lock(&k->lock);
    for (uint32_t i = 0; i < n; i++) {
        if (!want[i] || !tmp[2 * i + 1]) continue;
        uint32_t q = lo + i;
        if (!ran[i] && !(barrier && rs[i] <= barrier) && !bhook.noreset) {
            rule++;
            continue;
        }
        if (__atomic_load_n(&m->gen[q], __ATOMIC_SEQ_CST) != g0[i] && !bhook.nogen) {
            touched++;
            continue;
        }
        k->val[q] = tmp[2 * i];
        k->gen[q] = g0[i];
        kept++;
    }
    pthread_mutex_unlock(&k->lock);
    bstat_add(BS_READS, 1);
    bstat_add(BS_KEPT, kept);
    bstat_add(BS_RULE, rule);
    bstat_add(BS_TOUCHED, touched);
    bstat_line();
    return 1;
}

static void batch_totals(void)
{
    if (!__atomic_load_n(&btotal[BS_READS], __ATOMIC_RELAXED)) return;
    vkb_log_info_always("query batch: run: %llu late-pool reads batched, %llu answers kept, %llu reads answered from them, not kept: %llu (reset "
             "not run on the server yet) %llu (query reset or ended since)",
             (unsigned long long)btotal[BS_READS], (unsigned long long)btotal[BS_KEPT], (unsigned long long)btotal[BS_USED],
             (unsigned long long)btotal[BS_RULE], (unsigned long long)btotal[BS_TOUCHED]);
}

/* ------------------------------------------------------------------ late pools: reads sent ahead (VKBRIDGE_QUERY_AHEAD)
 *
 * Ghostrunner (UE4 through DXVK) on a Mali-G925 tablet, 12-10 (session 49, query batch on): UE4's render thread read ~1.1 M query results a
 * 10 s, 98 % from the mirror; the 10-23k that still went to the server ('why: stuck', late pools after LATE_MS) cost that thread
 * 3.0-3.8 s of every 10 s (0.33 ms a round trip, the server's handler 8 us). The batch made each of them bring its block, but each is
 * still a round trip the thread waits on.
 *
 * So with VKBRIDGE_QUERY_AHEAD=1 (off by default; needs the batch, whose rules it keeps) a late pool's ask is not a round trip: the
 * client sends vkbQueryAhead with no reply - the block's readable range (as the batch reads it) and, per query, the gen it is asked
 * for (0 = not wanted: a host reset in flight, never reset, or the mirror has it) - and answers this read from the mirror (not ready)
 * as it would have for a poll under LATE_MS. The server runs it in the process's order (after every request queued before it,
 * the queries' host resets included), reads the range once without WAIT, and for each available wanted query writes {gen, value}
 * into this pool's answer slots in the mirror's slab (server_qahead.c; CPU writes, gen 0 first: a seqlock). A later read takes an
 * answer only when its gen is the query's gen NOW (a host reset, an end or a vkCmdResetQueryPool recorded since changes it), so an
 * answer for an older use is never used; pools ever reset on the GPU stay out (the batch's rule). The answer slots are never
 * written by the GPU (issue #37's exactness: one word per answer, read between two loads of its gen).
 * Cost: 16 bytes of shared memory per query of every mirrored pool with the switch on (DXVK's 16384-query pool: 256 KB), one
 * request (~1 KB) per late pool per LATE_MS while a thread polls it, the server's read of up to 272 queries per request.
 * The asks that find a pool late (the late probe, the 200 ms rule) stay synchronous: they decide lateness. */
static int ahead_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("VKBRIDGE_QUERY_AHEAD");
        int on = e && !strcmp(e, "1") && batch_on();
        if (on)
            vkb_log_info_always("query ahead: on: a late pool's server read is sent ahead with no reply; the server writes the block's ready "
                                "answers into the mirror's memory (VKBRIDGE_QUERY_AHEAD=1; off by default)");
        else if (e && !strcmp(e, "1"))
            vkb_log_info_always("query ahead: off: it needs the query batch (VKBRIDGE_QUERY_BATCH)");
        v = on;
    }
    return v;
}

/* Reads sent ahead for this long with no answer used: the next ask is a round trip, as without the switch (a server that refuses
 * the request, or answers that never come, must not leave a query not ready for good: the DRG hang class above) */
#define AHEAD_DRY_MS 100

enum { AS_SENT, AS_USED, AS_DRY, AS_N };
static uint64_t astat[AS_N], atotal[AS_N];
static uint32_t astat_at;

static void astat_add(int i, uint64_t n)
{
    __atomic_add_fetch(&astat[i], n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&atotal[i], n, __ATOMIC_RELAXED);
    uint32_t now = now_ms(), at = __atomic_load_n(&astat_at, __ATOMIC_RELAXED);
    if (!at) {
        __atomic_compare_exchange_n(&astat_at, &at, now ? now : 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return;
    }
    if (now - at < 10000 || !__atomic_compare_exchange_n(&astat_at, &at, now ? now : 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    uint64_t sent = __atomic_exchange_n(&astat[AS_SENT], 0, __ATOMIC_RELAXED), used = __atomic_exchange_n(&astat[AS_USED], 0, __ATOMIC_RELAXED),
             dry = __atomic_exchange_n(&astat[AS_DRY], 0, __ATOMIC_RELAXED);
    vkb_log_info_always("query ahead: %.1fs: %llu late-pool reads sent ahead (no round trip), %llu reads answered from the server's answers, "
                        "%llu asked of the server after %d ms with no answer", (now - at) / 1000.0, (unsigned long long)sent,
                        (unsigned long long)used, (unsigned long long)dry, AHEAD_DRY_MS);
}

/* A query's answer from the server's slots, for its current use: 1 and *v set, else 0. */
static int ahead_get(vkb_qmirror *m, uint32_t q, uint64_t *v)
{
    uint32_t g = __atomic_load_n(&m->gen[q], __ATOMIC_SEQ_CST);
    if (g < 2 || (g & 1)) return 0;
    uint64_t *a = m->ans + 2 * (size_t)q;
    uint64_t g1 = __atomic_load_n(&a[0], __ATOMIC_ACQUIRE);
    if (g1 != g) return 0;
    uint64_t val = __atomic_load_n(&a[1], __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&a[0], __ATOMIC_RELAXED) != g1) return 0;
    *v = val;
    return 1;
}

/* A late pool's read answered from the mirror and the server's answers: 1 when every query has one (*result, data as the driver
 * writes them without WAIT/PARTIAL), 0 = on to the mirror's own path. */
static int ahead_answer(vkb_qmirror *m, uint32_t first, uint32_t count, void *data, VkDeviceSize stride, VkQueryResultFlags flags,
                        VkResult *result)
{
    /* any flags, as batch_answer: an answer here is final and available (WAIT has nothing to wait for, PARTIAL gets the final value) */
    if (!m->ans || !m->gen || count > BATCH_MAX_ASK || __atomic_load_n(&m->gpu_reset, __ATOMIC_SEQ_CST)) return 0;
    uint64_t vals[BATCH_MAX_ASK];
    uint32_t used = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t q = first + i;
        uint64_t v = __atomic_load_n(&m->value[q], __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&m->mirrored[q], __ATOMIC_ACQUIRE) && v != PENDING) {
            vals[i] = v;
            continue;
        }
        if (!ahead_get(m, q, &vals[i])) return 0;
        used++;
    }
    if (!used) return 0;
    int b64 = (flags & VK_QUERY_RESULT_64_BIT) != 0, avail = (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t *out = (uint8_t *)data + (size_t)i * stride;
        if (__atomic_load_n(&m->nr_polls[first + i], __ATOMIC_RELAXED)) __atomic_store_n(&m->nr_polls[first + i], 0, __ATOMIC_RELAXED);
        if (b64) {
            uint64_t a[2] = {vals[i], 1};
            memcpy(out, a, avail ? 16 : 8);
        } else {
            uint32_t a[2] = {(uint32_t)vals[i], 1};
            memcpy(out, a, avail ? 8 : 4);
        }
    }
    __atomic_store_n(&m->ahead_dry, 0, __ATOMIC_RELAXED);
    astat_add(AS_USED, used);
    *result = VK_SUCCESS;
    return 1;
}

/* The ask of a late pool, sent ahead with no reply instead of a round trip: 1 = sent (the caller answers from the mirror), 0 = ask the
 * server as before. Same range as the batch read (the readable run of the block around the asked queries). */
static int ahead_send(vkb_device *d, vkb_qmirror *m, VkQueryPool pool, uint32_t first, uint32_t count, VkQueryResultFlags flags)
{
    if (!m->ans || !m->gen || !count || count > BATCH_MAX_ASK || __atomic_load_n(&m->gpu_reset, __ATOMIC_SEQ_CST)) return 0;
    if (flags & ~(VkQueryResultFlags)(VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)) return 0;
    if (!(flags & VK_QUERY_RESULT_64_BIT) && m->type != VK_QUERY_TYPE_OCCLUSION) return 0; /* the batch's 32-bit timestamp rule */
    uint32_t now = now_ms(), at = __atomic_load_n(&m->ahead_at, __ATOMIC_RELAXED), dry = __atomic_load_n(&m->ahead_dry, __ATOMIC_RELAXED);
    if (!dry || (at && now - at >= AHEAD_DRY_MS)) __atomic_store_n(&m->ahead_dry, now ? now : 1, __ATOMIC_RELAXED); /* a new run of asks */
    else if (now - dry >= AHEAD_DRY_MS) {
        __atomic_store_n(&m->ahead_dry, now ? now : 1, __ATOMIC_RELAXED);
        astat_add(AS_DRY, 1);
        return 0;
    }
    /* one request a pool per LATE_MS: the server reads the whole block each time */
    if (at && now - at < LATE_MS) return 1;
    __atomic_store_n(&m->ahead_at, now ? now : 1, __ATOMIC_RELAXED);
    uint32_t blo = first & ~(BATCH_BLOCK - 1), bhi = blo + BATCH_BLOCK;
    if (bhi < first + count) bhi = first + count;
    if (bhi > m->count) bhi = m->count;
    uint32_t bn = bhi - blo;
    uint32_t g0[BATCH_BLOCK + BATCH_MAX_ASK];
    for (uint32_t i = 0; i < bn; i++) g0[i] = __atomic_load_n(&m->gen[blo + i], __ATOMIC_SEQ_CST);
    /* readable on the server when this runs there: reset from the host before (gen >= 2: its reset was queued before this request;
     * the request runs after it). The asked ones must be readable, or the read goes to the server as before. */
    uint32_t a0 = first - blo, a1 = first + count - blo, s0 = a0, e0 = a1;
    for (uint32_t j = a0; j < a1; j++)
        if (g0[j] < 2) return 0;
    while (s0 > 0 && g0[s0 - 1] >= 2) s0--;
    while (e0 < bn && g0[e0] >= 2) e0++;
    uint32_t lo = blo + s0, n = e0 - s0;
    qslab *sl = m->slab;
    vkb_call c;
    vkb_call_begin(&c, VKB_CMD_vkbQueryAhead, vkb_table_of((const void *)d));
    vkb_enc_u64(&c.e, vkb_remote((const void *)d));
    vkb_enc_u64(&c.e, (uint64_t)pool);
    vkb_enc_u32(&c.e, lo);
    vkb_enc_u32(&c.e, n);
    vkb_enc_u64(&c.e, (uint64_t)sl->mem);
    vkb_enc_u64(&c.e, (uint64_t)((m->ans - sl->base) + 2 * (size_t)lo) * 8); /* byte offset of query lo's answer in the slab's memory */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t q = lo + i, g = g0[s0 + i];
        int have = __atomic_load_n(&m->mirrored[q], __ATOMIC_ACQUIRE) && __atomic_load_n(&m->value[q], __ATOMIC_ACQUIRE) != PENDING;
        vkb_enc_u32(&c.e, !have && !(g & 1) ? g : 0); /* 0: not wanted (a host reset in flight, or the mirror has it) */
    }
    if (!vkb_call_exec_async(&c)) return 0;
    astat_add(AS_SENT, 1);
    return 1;
}

static void ahead_totals(void)
{
    if (!__atomic_load_n(&atotal[AS_SENT], __ATOMIC_RELAXED)) return;
    vkb_log_info_always("query ahead: run: %llu late-pool reads sent ahead, %llu reads answered from the server's answers, %llu asked of "
                        "the server after %d ms with no answer", (unsigned long long)atotal[AS_SENT], (unsigned long long)atotal[AS_USED],
                        (unsigned long long)atotal[AS_DRY], AHEAD_DRY_MS);
}

/* 1 = answered from the mirror (*result set); 0 = ask the server. */
int vkb_query_results(vkb_device *d, VkQueryPool pool, uint32_t first, uint32_t count, size_t size, void *data, VkDeviceSize stride,
                      VkQueryResultFlags flags, VkResult *result)
{
    stuck_probe.m = NULL;
    WHY(WHY_STATUS, "status flag");
    if (flags & VK_QUERY_RESULT_WITH_STATUS_BIT_KHR) return 0;
    vkb_qmirror *m = mirror_of(d, pool);
    if (!m) {
        if (d->qm && d->qm->disabled) {
            WHY(WHY_DISABLED, "mirror disabled");
            if (d->instance && d->instance->vkd3d)
                VKB_ONCE(VKB_LOG_INFO, "query mirror: a vkd3d-proton process read query results from the host with the mirror off (the server "
                                       "answers, so they are right; counted as 'mirror off' in the query reads line; "
                                       "VKBRIDGE_QUERY_MIRROR_VKD3D_OFF=none keeps the mirror)");
        }
        else WHY(WHY_NOPOOL, "pool not mirrored");
    } else WHY(WHY_RANGE, "range");
    if (!m || first >= m->count || count > m->count - first || !count) return 0;
    int b64 = (flags & VK_QUERY_RESULT_64_BIT) != 0, avail = (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != 0;
    size_t elem = (b64 ? 8 : 4) * (avail ? 2 : 1);
    WHY(WHY_SIZE, "size");
    if ((count - 1) * stride + elem > size) return 0;
    /* a late pool: queries kept from a batched read (above) */
    if (batch_on() && __atomic_load_n(&m->late, __ATOMIC_RELAXED) && batch_answer(m, first, count, data, stride, flags, result)) return 1;
    /* a late pool: the server's answers to reads sent ahead (above) */
    if (m->ans && __atomic_load_n(&m->late, __ATOMIC_RELAXED) && ahead_answer(m, first, count, data, stride, flags, result)) return 1;
    int all = 1;
    uint32_t first_nr = UINT32_MAX;
    WHY(WHY_NOTMIRRORED, "query not mirrored (reset, or not ended in a finished primary)");
    for (uint32_t q = first; q < first + count; q++) {
        if (!__atomic_load_n(&m->mirrored[q], __ATOMIC_ACQUIRE)) return 0;
        int rq = __atomic_load_n(&m->value[q], __ATOMIC_ACQUIRE) != PENDING;
        all &= rq;
        if (!rq && first_nr == UINT32_MAX) first_nr = q;
    }
    WHY(WHY_WAIT, "WAIT on a query not ready");
    if (!all && (flags & VK_QUERY_RESULT_WAIT_BIT)) return 0; /* the server waits */
    /* VKBRIDGE_QUERY_NOTREADY_WIRE=1 asks the server on every not-ready answer, so a query stuck in the
     * mirror is never answered "not ready" from it alone; the stuck check below is for the default. */
    WHY(WHY_NRWIRE, "not ready in the mirror (VKBRIDGE_QUERY_NOTREADY_WIRE=1)");
    if (!all && notready_wire()) return 0; /* the driver may have it before the mirror's copy ran */
    uint32_t held = 0;
    int ask = !all ? stuck_ask(m, first_nr, &held) : 0;
    /* a pool known late: the ask sent ahead, this read answered from the mirror as under LATE_MS (VKBRIDGE_QUERY_AHEAD) */
    if (ask == 1 && m->ans && __atomic_load_n(&m->late, __ATOMIC_RELAXED) && ahead_send(d, m, pool, first, count, flags)) ask = 0;
    if (ask) {
        if (ask == 2) WHY(WHY_LATE, "late probe: not ready in the mirror for VKBRIDGE_QUERY_LATE_PROBE_MS (asked once)");
        else WHY(WHY_STUCK, "not ready in the mirror for VKBRIDGE_QUERY_STUCK_MS (asked once)");
        stuck_probe.m = m;
        stuck_probe.pool = pool;
        stuck_probe.first = first;
        stuck_probe.count = count;
        stuck_probe.ms = held;
        stuck_probe.detect = !__atomic_load_n(&m->late, __ATOMIC_RELAXED) || ask == 2;
        return 0;
    }
    int ready_all = 1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t q = first + i;
        uint8_t *out = (uint8_t *)data + (size_t)i * stride;
        /* One load: the answer and its value come from the same word. */
        uint64_t v = __atomic_load_n(&m->value[q], __ATOMIC_ACQUIRE);
        int ready = v != PENDING;
        if (!ready) v = 0;
        ready_all &= ready;
        /* A run of not-ready answers ends when the query is seen ready. */
        if (ready && __atomic_load_n(&m->nr_polls[q], __ATOMIC_RELAXED)) __atomic_store_n(&m->nr_polls[q], 0, __ATOMIC_RELAXED);
        /* Not available: the value is written only with PARTIAL (0 is a valid partial result). */
        if (ready || (flags & VK_QUERY_RESULT_PARTIAL_BIT)) {
            if (b64) memcpy(out, &v, 8);
            else {
                uint32_t v32 = (uint32_t)v;
                memcpy(out, &v32, 4);
            }
        }
        if (avail) {
            if (b64) {
                uint64_t a = ready;
                memcpy(out + 8, &a, 8);
            } else {
                uint32_t a = ready;
                memcpy(out + 4, &a, 4);
            }
        }
    }
    /* With PARTIAL every value is written: Mesa then says VK_SUCCESS (the spec only requires
     * VK_NOT_READY without WAIT and PARTIAL), and so does this, to match the wire. */
    *result = ready_all || (flags & VK_QUERY_RESULT_PARTIAL_BIT) ? VK_SUCCESS : VK_NOT_READY;
    qstat_local(&qs.mirror);
    return 1;
}
