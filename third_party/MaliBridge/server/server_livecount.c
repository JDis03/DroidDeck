/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * LIVECOUNT (log only, on by default): the driver's live objects per kind, created minus destroyed, counted at the bottom of
 * t->real (beneath server_cbpool.c and every layer: what reaches the driver, the bridge's own objects included).
 * Why: 's census 12-11 (Sekiro on the X820, s8h10x, 45 min): the server's 4 KB single-page /dev/mali0 regions grow ~49 a
 * minute all session and are never unmapped (~59/min with VKBRIDGE_CBPOOL=1), while the bridge's own memory stays flat; the long
 * sessions that end at the kernel's mapping limit (Clair Obscur, G2) grow the same way, and no line said which driver object
 * stands behind them (VMA probe 5, 12-09: query pools and compute pipelines add one 4 KB region each; fences, events,
 * semaphores none). This line names the kind whose live count grows with them.
 *   - "live objects (all devices): semaphores N (T timeline), fences, events, query pools, command pools, command buffers,
 *     descriptor pools, descriptor sets, buffers, buffer views, images, image views, samplers, pipelines, shader modules, memory;
 *     unattributed frees U; devices D", from server_vmawatch.c's watch thread with its 'memory mappings:' line (every 30 s past
 *     5,000 mappings), and every 5 min while there are fewer (no mappings line then).
 *   - "live objects, device I of pid P at its end: ..." once: when its process ended without destroying it, before the server's
 *     cleanup frees anything (server_conn.c), else at the start of its teardown (the counts = what was alive at the program's end).
 *   - The counts are the DRIVER's objects, the bridge's own among them: the client parks texel buffer views the app destroyed for
 *     reuse (client/bufview.c) and makes some buffers and memory of its own, so those kinds may read above what the app holds.
 *   - Command buffers and descriptor sets are counted per pool: a pool's destroy (and a descriptor pool's reset) frees its own.
 *     A free on a pool never seen, or of more than the pool holds, is counted as 'unattributed frees' (not taken off any count).
 *   - Cost: an atomic add per create/destroy; command buffer and descriptor set allocate/free and timeline semaphores take the
 *     device's lock and one hash lookup.
 * VKBRIDGE_LIVECOUNT=0: not installed (no line). VKBRIDGE_LIVECOUNT_EVERY=<s> (host tests): the all-devices line every s seconds.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    L_SEM, L_TIMELINE, L_FENCE, L_EVENT, L_QUERYPOOL, L_CMDPOOL, L_CMDBUF, L_DESCPOOL, L_DESCSET, L_BUFFER, L_BUFVIEW, L_IMAGE,
    L_IMGVIEW, L_SAMPLER, L_PIPELINE, L_MODULE, L_MEMORY, L_N
};
static const char *const l_name[L_N] = {"semaphores", "timeline", "fences", "events", "query pools", "command pools", "command buffers",
                                        "descriptor pools", "descriptor sets", "buffers", "buffer views", "images", "image views",
                                        "samplers", "pipelines", "shader modules", "memory"};

typedef struct { /* handle -> count; open addressing, linear probing, backward-shift deletion; key 0 = empty */
    uint64_t *k, *v;
    size_t cap, n;
} lc_map;

static size_t m_pos(const lc_map *m, uint64_t key)
{
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 17) & (m->cap - 1);
}
static uint64_t *m_slot(lc_map *m, uint64_t key, int make) /* the value slot, NULL: not there (or no memory) */
{
    if (!key) return NULL;
    if (m->cap) {
        for (size_t i = m_pos(m, key);; i = (i + 1) & (m->cap - 1)) {
            if (m->k[i] == key) return &m->v[i];
            if (!m->k[i]) break;
        }
    }
    if (!make) return NULL;
    if ((m->n + 1) * 4 > m->cap * 3) {
        size_t nc = m->cap ? m->cap * 2 : 64;
        uint64_t *nk = calloc(nc, sizeof(*nk)), *nv = calloc(nc, sizeof(*nv));
        if (!nk || !nv) {
            free(nk);
            free(nv);
            return NULL;
        }
        lc_map o = *m;
        m->k = nk, m->v = nv, m->cap = nc;
        for (size_t i = 0; i < o.cap; i++)
            if (o.k[i]) {
                size_t j = m_pos(m, o.k[i]);
                while (m->k[j]) j = (j + 1) & (m->cap - 1);
                m->k[j] = o.k[i], m->v[j] = o.v[i];
            }
        free(o.k);
        free(o.v);
    }
    size_t i = m_pos(m, key);
    while (m->k[i]) i = (i + 1) & (m->cap - 1);
    m->k[i] = key, m->v[i] = 0, m->n++;
    return &m->v[i];
}
static int m_del(lc_map *m, uint64_t key, uint64_t *val) /* 1: was there (its value in *val) */
{
    if (!key || !m->cap) return 0;
    size_t i = m_pos(m, key);
    for (;; i = (i + 1) & (m->cap - 1)) {
        if (!m->k[i]) return 0;
        if (m->k[i] == key) break;
    }
    if (val) *val = m->v[i];
    m->k[i] = 0, m->v[i] = 0, m->n--;
    for (size_t j = (i + 1) & (m->cap - 1); m->k[j]; j = (j + 1) & (m->cap - 1)) {
        size_t home = m_pos(m, m->k[j]);
        if ((j > i && (home <= i || home > j)) || (j < i && home <= i && home > j)) {
            m->k[i] = m->k[j], m->v[i] = m->v[j];
            m->k[j] = 0, m->v[j] = 0;
            i = j;
        }
    }
    return 1;
}

typedef struct lc_dev {
    VkDevice dev;
    vkb_srv_table *t;
    vkb_dispatch nx; /* what t->real had beneath */
    long live[L_N];  /* atomic */
    long unattributed;
    int said; /* its end line written (once) */
    pthread_mutex_t lk; /* the maps */
    lc_map cbs_of, sets_of, timeline;
    struct lc_dev *next;
} lc_dev;

static pthread_mutex_t g_lk = PTHREAD_MUTEX_INITIALIZER;
static lc_dev *g_devs;
/* devices past their end: kept (a few KB each), never freed. A layer above may still call through these wrappers after the
 * device's notes went (server_unboundmem.c lets held vkFreeMemory calls go at the device's end); the wrappers then find the
 * old entry and its driver entry points (the host suite's unboundmem steps 4 and 7 lost their end line without this). */
static lc_dev *g_dead;

static lc_dev *find(VkDevice d)
{
    pthread_mutex_lock(&g_lk);
    lc_dev *x = g_devs;
    while (x && x->dev != d) x = x->next;
    if (!x)
        for (x = g_dead; x && x->dev != d; x = x->next) {
        }
    pthread_mutex_unlock(&g_lk);
    return x;
}

#define H(x) ((uint64_t)(uintptr_t)(x))
#define ADD(x, k, by) __atomic_add_fetch(&(x)->live[k], (long)(by), __ATOMIC_RELAXED)

/* the simple kinds: one handle made, one destroyed */
#define PAIR(Obj, Info, K)                                                                                                       \
    static VKAPI_ATTR VkResult VKAPI_CALL lc_Create##Obj(VkDevice d, const Info *ci, const VkAllocationCallbacks *a, Vk##Obj *o) \
    {                                                                                                                            \
        lc_dev *x = find(d);                                                                                                     \
        VkResult r = x->nx.vkCreate##Obj(d, ci, a, o);                                                                           \
        if (r == VK_SUCCESS && o && *o) ADD(x, K, 1);                                                                            \
        return r;                                                                                                                \
    }                                                                                                                            \
    static VKAPI_ATTR void VKAPI_CALL lc_Destroy##Obj(VkDevice d, Vk##Obj o, const VkAllocationCallbacks *a)                     \
    {                                                                                                                            \
        lc_dev *x = find(d);                                                                                                     \
        if (o) ADD(x, K, -1);                                                                                                    \
        x->nx.vkDestroy##Obj(d, o, a);                                                                                           \
    }
PAIR(Fence, VkFenceCreateInfo, L_FENCE)
PAIR(Event, VkEventCreateInfo, L_EVENT)
PAIR(QueryPool, VkQueryPoolCreateInfo, L_QUERYPOOL)
PAIR(Buffer, VkBufferCreateInfo, L_BUFFER)
PAIR(BufferView, VkBufferViewCreateInfo, L_BUFVIEW)
PAIR(Image, VkImageCreateInfo, L_IMAGE)
PAIR(ImageView, VkImageViewCreateInfo, L_IMGVIEW)
PAIR(Sampler, VkSamplerCreateInfo, L_SAMPLER)
PAIR(ShaderModule, VkShaderModuleCreateInfo, L_MODULE)
#undef PAIR

static VKAPI_ATTR VkResult VKAPI_CALL lc_CreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a, VkSemaphore *o)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkCreateSemaphore(d, ci, a, o);
    if (r != VK_SUCCESS || !o || !*o) return r;
    ADD(x, L_SEM, 1);
    for (const VkBaseInStructure *s = ci ? (const VkBaseInStructure *)ci->pNext : NULL; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO &&
            ((const VkSemaphoreTypeCreateInfo *)s)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE) {
            pthread_mutex_lock(&x->lk);
            if (m_slot(&x->timeline, H(*o), 1)) x->live[L_TIMELINE]++;
            pthread_mutex_unlock(&x->lk);
            break;
        }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL lc_DestroySemaphore(VkDevice d, VkSemaphore o, const VkAllocationCallbacks *a)
{
    lc_dev *x = find(d);
    if (o) {
        ADD(x, L_SEM, -1);
        pthread_mutex_lock(&x->lk);
        if (x->timeline.n && m_del(&x->timeline, H(o), NULL)) x->live[L_TIMELINE]--;
        pthread_mutex_unlock(&x->lk);
    }
    x->nx.vkDestroySemaphore(d, o, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL lc_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *m)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkAllocateMemory(d, ai, a, m);
    if (r == VK_SUCCESS && m && *m) ADD(x, L_MEMORY, 1);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL lc_FreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a)
{
    lc_dev *x = find(d);
    if (m) ADD(x, L_MEMORY, -1);
    x->nx.vkFreeMemory(d, m, a);
}

static void count_pipes(lc_dev *x, uint32_t n, const VkPipeline *p)
{
    long k = 0;
    for (uint32_t i = 0; p && i < n; i++) k += p[i] != VK_NULL_HANDLE;
    if (k) ADD(x, L_PIPELINE, k);
}
static VKAPI_ATTR VkResult VKAPI_CALL lc_CreateGraphicsPipelines(VkDevice d, VkPipelineCache pc, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                const VkAllocationCallbacks *a, VkPipeline *p)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkCreateGraphicsPipelines(d, pc, n, ci, a, p);
    count_pipes(x, n, p); /* what the driver handed out, whatever the result (a failed one is null) */
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL lc_CreateComputePipelines(VkDevice d, VkPipelineCache pc, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                               const VkAllocationCallbacks *a, VkPipeline *p)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkCreateComputePipelines(d, pc, n, ci, a, p);
    count_pipes(x, n, p);
    return r;
}
static VKAPI_ATTR void VKAPI_CALL lc_DestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a)
{
    lc_dev *x = find(d);
    if (p) ADD(x, L_PIPELINE, -1);
    x->nx.vkDestroyPipeline(d, p, a);
}

/* pools: their own buffers / sets go with them */
static VKAPI_ATTR VkResult VKAPI_CALL lc_CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *o)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkCreateCommandPool(d, ci, a, o);
    if (r == VK_SUCCESS && o && *o) {
        ADD(x, L_CMDPOOL, 1);
        pthread_mutex_lock(&x->lk);
        m_slot(&x->cbs_of, H(*o), 1);
        pthread_mutex_unlock(&x->lk);
    }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL lc_DestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a)
{
    lc_dev *x = find(d);
    if (p) {
        uint64_t had = 0;
        ADD(x, L_CMDPOOL, -1);
        pthread_mutex_lock(&x->lk);
        if (m_del(&x->cbs_of, H(p), &had)) x->live[L_CMDBUF] -= (long)had;
        pthread_mutex_unlock(&x->lk);
    }
    x->nx.vkDestroyCommandPool(d, p, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL lc_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *o)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkAllocateCommandBuffers(d, ai, o);
    if (r == VK_SUCCESS && ai && o) {
        uint64_t k = 0;
        for (uint32_t i = 0; i < ai->commandBufferCount; i++) k += o[i] != NULL;
        pthread_mutex_lock(&x->lk);
        uint64_t *v = m_slot(&x->cbs_of, H(ai->commandPool), 1); /* a pool made before this device's counts: noted from here */
        if (v) *v += k;
        x->live[L_CMDBUF] += (long)k;
        pthread_mutex_unlock(&x->lk);
    }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL lc_FreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cbs)
{
    lc_dev *x = find(d);
    uint64_t k = 0;
    for (uint32_t i = 0; cbs && i < n; i++) k += cbs[i] != NULL;
    x->nx.vkFreeCommandBuffers(d, p, n, cbs);
    if (!k) return;
    pthread_mutex_lock(&x->lk);
    uint64_t *v = m_slot(&x->cbs_of, H(p), 0), take = v ? (k < *v ? k : *v) : 0;
    if (v) *v -= take;
    x->live[L_CMDBUF] -= (long)take;
    x->unattributed += (long)(k - take);
    pthread_mutex_unlock(&x->lk);
}

static VKAPI_ATTR VkResult VKAPI_CALL lc_CreateDescriptorPool(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a,
                                                             VkDescriptorPool *o)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkCreateDescriptorPool(d, ci, a, o);
    if (r == VK_SUCCESS && o && *o) {
        ADD(x, L_DESCPOOL, 1);
        pthread_mutex_lock(&x->lk);
        m_slot(&x->sets_of, H(*o), 1);
        pthread_mutex_unlock(&x->lk);
    }
    return r;
}
static VKAPI_ATTR void VKAPI_CALL lc_DestroyDescriptorPool(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks *a)
{
    lc_dev *x = find(d);
    if (p) {
        uint64_t had = 0;
        ADD(x, L_DESCPOOL, -1);
        pthread_mutex_lock(&x->lk);
        if (m_del(&x->sets_of, H(p), &had)) x->live[L_DESCSET] -= (long)had;
        pthread_mutex_unlock(&x->lk);
    }
    x->nx.vkDestroyDescriptorPool(d, p, a);
}
static VKAPI_ATTR VkResult VKAPI_CALL lc_ResetDescriptorPool(VkDevice d, VkDescriptorPool p, VkDescriptorPoolResetFlags f)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkResetDescriptorPool(d, p, f);
    pthread_mutex_lock(&x->lk);
    uint64_t *v = m_slot(&x->sets_of, H(p), 0);
    if (v) x->live[L_DESCSET] -= (long)*v, *v = 0;
    pthread_mutex_unlock(&x->lk);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL lc_AllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *o)
{
    lc_dev *x = find(d);
    VkResult r = x->nx.vkAllocateDescriptorSets(d, ai, o);
    if (r == VK_SUCCESS && ai && o) {
        uint64_t k = 0;
        for (uint32_t i = 0; i < ai->descriptorSetCount; i++) k += o[i] != VK_NULL_HANDLE;
        pthread_mutex_lock(&x->lk);
        uint64_t *v = m_slot(&x->sets_of, H(ai->descriptorPool), 1);
        if (v) *v += k;
        x->live[L_DESCSET] += (long)k;
        pthread_mutex_unlock(&x->lk);
    }
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL lc_FreeDescriptorSets(VkDevice d, VkDescriptorPool p, uint32_t n, const VkDescriptorSet *s)
{
    lc_dev *x = find(d);
    uint64_t k = 0;
    for (uint32_t i = 0; s && i < n; i++) k += s[i] != VK_NULL_HANDLE;
    VkResult r = x->nx.vkFreeDescriptorSets(d, p, n, s);
    if (!k) return r;
    pthread_mutex_lock(&x->lk);
    uint64_t *v = m_slot(&x->sets_of, H(p), 0), take = v ? (k < *v ? k : *v) : 0;
    if (v) *v -= take;
    x->live[L_DESCSET] -= (long)take;
    x->unattributed += (long)(k - take);
    pthread_mutex_unlock(&x->lk);
    return r;
}

/* ------------------------------------------------------------------ the lines */

static int every_s = -1; /* VKBRIDGE_LIVECOUNT_EVERY */

int vkb_livecount_every(void)
{
    if (every_s < 0) {
        const char *v = vkb_srv_env_global("VKBRIDGE_LIVECOUNT_EVERY");
        int e = v && *v ? atoi(v) : 0;
        every_s = e > 0 ? e : 0;
    }
    return every_s;
}

static void counts_text(const long *c, long unattributed, char *out, size_t cap)
{
    size_t n = 0;
    for (int k = 0; k < L_N && n < cap; k++) {
        if (k == L_TIMELINE) continue;
        int w = snprintf(out + n, cap - n, "%s%s %ld", k ? ", " : "", l_name[k], c[k]);
        if (w > 0) n += (size_t)w;
        if (k == L_SEM && n < cap) {
            w = snprintf(out + n, cap - n, " (%ld timeline)", c[L_TIMELINE]);
            if (w > 0) n += (size_t)w;
        }
    }
    if (n < cap) snprintf(out + n, cap - n, "; unattributed frees %ld", unattributed);
}

static void read_dev(lc_dev *x, long *c, long *un)
{
    pthread_mutex_lock(&x->lk);
    for (int k = 0; k < L_N; k++) c[k] += __atomic_load_n(&x->live[k], __ATOMIC_RELAXED);
    *un += x->unattributed;
    pthread_mutex_unlock(&x->lk);
}

/* every device's counts summed (server_vmawatch.c's watch thread); nothing while there is no device */
void vkb_livecount_log(void)
{
    long c[L_N] = {0}, un = 0;
    int devs = 0;
    pthread_mutex_lock(&g_lk);
    for (lc_dev *x = g_devs; x; x = x->next) read_dev(x, c, &un), devs++;
    pthread_mutex_unlock(&g_lk);
    if (!devs) return;
    char line[1024];
    counts_text(c, un, line, sizeof(line));
    VKB_INFO("live objects (all devices): %s; devices %d", line, devs);
}

/* the device's end, once (server_conn.c: before the cleanup of a process that left it alive, and at the teardown's start) */
void vkb_livecount_device_end(vkb_srv_table *t)
{
    lc_dev *x = find(t->device);
    if (!x || __atomic_exchange_n(&x->said, 1, __ATOMIC_ACQ_REL)) return;
    long c[L_N] = {0}, un = 0;
    read_dev(x, c, &un);
    char line[1024];
    counts_text(c, un, line, sizeof(line));
    VKB_INFO("live objects, device %u of pid %d at its end: %s", t->id, t->proc ? t->proc->pid : 0, line);
}

void vkb_livecount_device_init(vkb_srv_table *t)
{
    const char *v = vkb_srv_env_global("VKBRIDGE_LIVECOUNT");
    if (v && !strcmp(v, "0")) return;
    vkb_dispatch *r = &t->real;
    lc_dev *x = calloc(1, sizeof(*x));
    if (!x) return;
    pthread_mutex_init(&x->lk, NULL);
    x->dev = t->device;
    x->t = t;
    x->nx = *r;
#define PAIRHOOK(Obj)                                                   \
    if (r->vkCreate##Obj && r->vkDestroy##Obj) {                        \
        r->vkCreate##Obj = lc_Create##Obj;                              \
        r->vkDestroy##Obj = lc_Destroy##Obj;                            \
    }
    PAIRHOOK(Semaphore)
    PAIRHOOK(Fence)
    PAIRHOOK(Event)
    PAIRHOOK(QueryPool)
    PAIRHOOK(Buffer)
    PAIRHOOK(BufferView)
    PAIRHOOK(Image)
    PAIRHOOK(ImageView)
    PAIRHOOK(Sampler)
    PAIRHOOK(ShaderModule)
    PAIRHOOK(CommandPool)
    PAIRHOOK(DescriptorPool)
#undef PAIRHOOK
    if (r->vkAllocateMemory && r->vkFreeMemory) {
        r->vkAllocateMemory = lc_AllocateMemory;
        r->vkFreeMemory = lc_FreeMemory;
    }
    if (r->vkDestroyPipeline) {
        r->vkDestroyPipeline = lc_DestroyPipeline;
        if (r->vkCreateGraphicsPipelines) r->vkCreateGraphicsPipelines = lc_CreateGraphicsPipelines;
        if (r->vkCreateComputePipelines) r->vkCreateComputePipelines = lc_CreateComputePipelines;
    }
    /* a pool's own: only with the pool's create and destroy counted (else its buffers / sets would never be taken off) */
    if (r->vkCreateCommandPool == lc_CreateCommandPool && r->vkAllocateCommandBuffers && r->vkFreeCommandBuffers) {
        r->vkAllocateCommandBuffers = lc_AllocateCommandBuffers;
        r->vkFreeCommandBuffers = lc_FreeCommandBuffers;
    }
    if (r->vkCreateDescriptorPool == lc_CreateDescriptorPool && r->vkAllocateDescriptorSets && r->vkFreeDescriptorSets && r->vkResetDescriptorPool) {
        r->vkAllocateDescriptorSets = lc_AllocateDescriptorSets;
        r->vkFreeDescriptorSets = lc_FreeDescriptorSets;
        r->vkResetDescriptorPool = lc_ResetDescriptorPool;
    }
    pthread_mutex_lock(&g_lk);
    x->next = g_devs;
    g_devs = x;
    pthread_mutex_unlock(&g_lk);
}

/* after the device's teardown calls (server_children.c's destroys go through the wrappers): its notes go, the entry stays (g_dead) */
void vkb_livecount_device_destroy(vkb_srv_table *t)
{
    pthread_mutex_lock(&g_lk);
    lc_dev **pp = &g_devs;
    while (*pp && (*pp)->t != t) pp = &(*pp)->next;
    lc_dev *x = *pp;
    if (x) *pp = x->next;
    pthread_mutex_unlock(&g_lk);
    if (!x) return;
    pthread_mutex_lock(&x->lk);
    free(x->cbs_of.k), free(x->cbs_of.v), free(x->sets_of.k), free(x->sets_of.v), free(x->timeline.k), free(x->timeline.v);
    memset(&x->cbs_of, 0, sizeof(x->cbs_of)), memset(&x->sets_of, 0, sizeof(x->sets_of)), memset(&x->timeline, 0, sizeof(x->timeline));
    x->said = 1;
    pthread_mutex_unlock(&x->lk);
    pthread_mutex_lock(&g_lk);
    x->next = g_dead; /* its lock and driver entry points stay valid for late calls; its maps start empty again */
    g_dead = x;
    pthread_mutex_unlock(&g_lk);
}
