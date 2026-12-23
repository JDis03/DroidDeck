/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * descgrow_unit (DGFAST): server/server_descgrow.c (VKBRIDGE_DESC_GROW=1) on its own over a fake driver, no GPU.
 * The fake driver keeps every descriptor (a 64-bit value: the image view handle, 0 = null) and counts what a real driver would
 * fault or silently get wrong: an access to a set whose pool was destroyed or reset (also one that becomes so DURING the call:
 * the race), and an element past a binding's size. A model holds what the app wrote.
 *   1  random single-thread program (null fill, writes inside and past the small size, null tails, copies both ways, copies
 *      from past a null-filled and a not null-filled source, binds): after every 500 ops what the driver holds = the model
 *   2  race, 8 rounds: 4 threads write+copy their own elements of a small CPU-heap set (each once: a write that lands in the
 *      old set after a growth moved it stays lost) and copy from a second one while a 5th thread grows the first by writes
 *      ever further past its size and a 6th binds the second (grown whole): no dead/out-of-range access, nothing lost
 *   3  cost per call (fake driver, nothing else): vkUpdateDescriptorSets of one descriptor, the layer vs the driver directly:
 *      w-gpu (write, no tracked set), w-cpu (write into the small CPU heap set), c-cpu (copy CPU heap -> shader-visible),
 *      c-cpu4 (4 copies in one call), c-grown (c-cpu from a CPU heap set that grew: its handle is replaced) - the layer's extra ns per call must stay under DGU_MAX_NS (default 8; w-gpu half of it:
 *      a call with no tracked set costs one table lookup per handle and nothing else; c-cpu4 twice it). Why 8: the whole server side of one such call (decode, every layer, lavapipe) is ~75 ns of CPU on this
 *      host (dgspeed_test.sh), so 8 ns is ~10%; the layer before DGFAST took +19 (w-cpu) and +23 (c-cpu) ns, and RE Village B arms
 * (DESC_GROW only) were 0.5-1 fps lower on the G925 tablet and the G720 tablet with ~85k such calls a second on the one ordered stream
 *   descgrow_unit [steps]     prints one line per step and "OK: ..." / "FAILED: ..." last
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- stubs of the server halves server_descgrow.c uses */
static int log_lines, quiet = 1;
void vkb_log(int level, const char *fmt, ...)
{
    __atomic_add_fetch(&log_lines, 1, __ATOMIC_RELAXED);
    if (quiet && level > VKB_LOG_WARN) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
}
int vkb_log_level(void) { return 0; }
const char *vkb_srv_env(const char *name) { return getenv(name); }
const char *vkb_pcache_dir(void) { return NULL; } /* VKBRIDGE_SV_SIZE's file: none here */
static vkb_srv_table T;
__thread vkb_srv_tls vkb_srv_tl; /* server_conn.c's: the table the request runs on (set per thread below) */
vkb_srv_table *vkb_srv_current_table(void) { return vkb_srv_tl.table; }

#include "../server/server_descgrow.c"

#define COUNT 262144u

/* ------------------------------------------------------------------ the fake driver */

typedef struct fl { uint32_t n; VkDescriptorSetLayoutBinding b[4]; int var; } fl;
typedef struct fset fset;
typedef struct fpool { int dead; pthread_mutex_t mu; fset **sets; uint32_t nsets, capsets; } fpool;
struct fset { fpool *pool; const fl *L; int dead; uint32_t size[4]; uint64_t *d[4]; };

static long err_dead, err_range, err_other, fake_calls;
static int fake_slow; /* race step: a short spin inside each update widens the windows */

static int bidx(const fl *L, uint32_t binding)
{
    for (uint32_t i = 0; i < L->n; i++)
        if (L->b[i].binding == binding) return (int)i;
    return -1;
}

static int alive(const fset *s) { return !__atomic_load_n(&s->dead, __ATOMIC_ACQUIRE) && !__atomic_load_n(&s->pool->dead, __ATOMIC_ACQUIRE); }

static void spin(void)
{
    static __thread unsigned n;
    int len = ++n % 8 ? 200 : 200000; /* now and then a long call (~0.1 ms): a growth must wait for it */
    for (volatile int i = 0; i < len; i++) {}
}

static uint64_t wval(const VkWriteDescriptorSet *w, uint32_t k)
{
    switch ((int)w->descriptorType) {
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return w->pImageInfo ? (uint64_t)(uintptr_t)w->pImageInfo[k].imageView : 0;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return w->pBufferInfo ? (uint64_t)(uintptr_t)w->pBufferInfo[k].buffer : 0;
    default: return 0;
    }
}

static void VKAPI_CALL f_update(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *cp)
{
    (void)d;
    __atomic_add_fetch(&fake_calls, 1, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < nw; i++) {
        fset *s = (fset *)(uintptr_t)w[i].dstSet;
        if (!s || !alive(s)) { __atomic_add_fetch(&err_dead, 1, __ATOMIC_RELAXED); continue; }
        int b = bidx(s->L, w[i].dstBinding);
        if (b < 0 || w[i].dstArrayElement + (uint64_t)w[i].descriptorCount > s->size[b]) { __atomic_add_fetch(&err_range, 1, __ATOMIC_RELAXED); continue; }
        if (fake_slow) spin();
        for (uint32_t k = 0; k < w[i].descriptorCount; k++) __atomic_store_n(&s->d[b][w[i].dstArrayElement + k], wval(&w[i], k), __ATOMIC_RELAXED);
        if (!alive(s)) __atomic_add_fetch(&err_dead, 1, __ATOMIC_RELAXED); /* destroyed while the driver wrote it */
    }
    for (uint32_t i = 0; i < nc; i++) {
        fset *s = (fset *)(uintptr_t)cp[i].srcSet, *t = (fset *)(uintptr_t)cp[i].dstSet;
        if (!s || !t || !alive(s) || !alive(t)) { __atomic_add_fetch(&err_dead, 1, __ATOMIC_RELAXED); continue; }
        int bs = bidx(s->L, cp[i].srcBinding), bt = bidx(t->L, cp[i].dstBinding);
        if (bs < 0 || bt < 0 || cp[i].srcArrayElement + (uint64_t)cp[i].descriptorCount > s->size[bs] ||
            cp[i].dstArrayElement + (uint64_t)cp[i].descriptorCount > t->size[bt]) {
            __atomic_add_fetch(&err_range, 1, __ATOMIC_RELAXED);
            continue;
        }
        if (fake_slow) spin();
        for (uint32_t k = 0; k < cp[i].descriptorCount; k++)
            __atomic_store_n(&t->d[bt][cp[i].dstArrayElement + k], __atomic_load_n(&s->d[bs][cp[i].srcArrayElement + k], __ATOMIC_RELAXED),
                             __ATOMIC_RELAXED);
        if (!alive(s) || !alive(t)) __atomic_add_fetch(&err_dead, 1, __ATOMIC_RELAXED);
    }
}

static VkResult VKAPI_CALL f_create_dsl(VkDevice d, const VkDescriptorSetLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
    (void)d, (void)a;
    fl *L = calloc(1, sizeof(*L));
    L->n = ci->bindingCount < 4 ? ci->bindingCount : 4;
    memcpy(L->b, ci->pBindings, L->n * sizeof(L->b[0]));
    L->var = -1;
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) {
            const VkDescriptorSetLayoutBindingFlagsCreateInfo *f = (const void *)p;
            for (uint32_t i = 0; i < f->bindingCount && i < L->n; i++)
                if (f->pBindingFlags[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT) L->var = (int)i;
        }
    *out = (VkDescriptorSetLayout)(uintptr_t)L;
    return VK_SUCCESS;
}
static void VKAPI_CALL f_destroy_dsl(VkDevice d, VkDescriptorSetLayout l, const VkAllocationCallbacks *a) { (void)d, (void)l, (void)a; }
static uintptr_t next_pl = 0x1000;
static VkResult VKAPI_CALL f_create_pl(VkDevice d, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineLayout *out)
{
    (void)d, (void)ci, (void)a;
    *out = (VkPipelineLayout)__atomic_add_fetch(&next_pl, 16, __ATOMIC_RELAXED);
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL f_create_pool(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorPool *out)
{
    (void)d, (void)ci, (void)a;
    fpool *p = calloc(1, sizeof(*p));
    pthread_mutex_init(&p->mu, NULL);
    *out = (VkDescriptorPool)(uintptr_t)p;
    return VK_SUCCESS;
}
static void kill_sets(fpool *p)
{
    pthread_mutex_lock(&p->mu);
    for (uint32_t i = 0; i < p->nsets; i++) __atomic_store_n(&p->sets[i]->dead, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&p->mu);
}
static void VKAPI_CALL f_destroy_pool(VkDevice d, VkDescriptorPool pool, const VkAllocationCallbacks *a)
{
    (void)d, (void)a;
    fpool *p = (fpool *)(uintptr_t)pool;
    if (!p) return;
    kill_sets(p);
    __atomic_store_n(&p->dead, 1, __ATOMIC_RELEASE); /* the memory stays: a late access is counted, not a crash */
}
static VkResult VKAPI_CALL f_reset_pool(VkDevice d, VkDescriptorPool pool, VkDescriptorPoolResetFlags f)
{
    (void)d, (void)f;
    kill_sets((fpool *)(uintptr_t)pool);
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL f_allocate(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *out)
{
    (void)d;
    fpool *p = (fpool *)(uintptr_t)ai->descriptorPool;
    if (!p || p->dead) { err_other++; return VK_ERROR_OUT_OF_POOL_MEMORY; }
    const VkDescriptorSetVariableDescriptorCountAllocateInfo *vc = NULL;
    for (const VkBaseInStructure *q = ai->pNext; q; q = q->pNext)
        if (q->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO) vc = (const void *)q;
    for (uint32_t i = 0; i < ai->descriptorSetCount; i++) {
        fset *s = calloc(1, sizeof(*s));
        s->pool = p;
        s->L = (const fl *)(uintptr_t)ai->pSetLayouts[i];
        for (uint32_t b = 0; b < s->L->n; b++) {
            s->size[b] = (int)b == s->L->var && vc ? vc->pDescriptorCounts[i] : s->L->b[b].descriptorCount;
            s->d[b] = calloc(s->size[b] ? s->size[b] : 1, sizeof(uint64_t));
        }
        pthread_mutex_lock(&p->mu);
        if (p->nsets == p->capsets) p->sets = realloc(p->sets, (p->capsets = p->capsets * 2 + 4) * sizeof(*p->sets));
        p->sets[p->nsets++] = s;
        pthread_mutex_unlock(&p->mu);
        out[i] = (VkDescriptorSet)(uintptr_t)s;
    }
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL f_free_sets(VkDevice d, VkDescriptorPool pool, uint32_t n, const VkDescriptorSet *sets)
{
    (void)d, (void)pool;
    for (uint32_t i = 0; i < n; i++)
        if (sets[i]) __atomic_store_n(&((fset *)(uintptr_t)sets[i])->dead, 1, __ATOMIC_RELEASE);
    return VK_SUCCESS;
}
static void VKAPI_CALL f_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n, const VkDescriptorSet *sets,
                              uint32_t nd, const uint32_t *dyn)
{
    (void)cb, (void)bp, (void)l, (void)first, (void)nd, (void)dyn;
    for (uint32_t i = 0; i < n; i++) {
        fset *s = (fset *)(uintptr_t)sets[i];
        if (!s || !alive(s)) __atomic_add_fetch(&err_dead, 1, __ATOMIC_RELAXED);
    }
}

/* ------------------------------------------------------------------ the app side */

static int failures, steps;
static void step(int ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    steps++;
    if (!ok) failures++;
    printf("  %s ", ok ? "ok  " : "FAIL");
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}

static VkDescriptorSetLayout Lcpu, Lgpu;
static VkPipelineLayout PL;

static VkDescriptorSetLayout make_layout(void)
{
    VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, NULL},
                                         {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, COUNT, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorBindingFlags f[2] = {0, VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                            VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT};
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, 2, f};
    VkDescriptorSetLayoutCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &fi,
                                          VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, 2, b};
    VkDescriptorSetLayout l = VK_NULL_HANDLE;
    T.dt.vkCreateDescriptorSetLayout(T.device, &ci, NULL, &l);
    return l;
}

static VkDescriptorSet make_set(VkDescriptorSetLayout l)
{
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, COUNT};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 1, 1, &ps};
    VkDescriptorPool p;
    T.dt.vkCreateDescriptorPool(T.device, &pci, NULL, &p);
    uint32_t cnt = COUNT;
    VkDescriptorSetVariableDescriptorCountAllocateInfo vi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO, NULL, 1, &cnt};
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, &vi, p, 1, &l};
    VkDescriptorSet s = VK_NULL_HANDLE;
    T.dt.vkAllocateDescriptorSets(T.device, &ai, &s);
    return s;
}

typedef struct { VkDescriptorSet id; uint64_t *m; } aset; /* the app's set and its model */

static aset new_aset(VkDescriptorSetLayout l)
{
    aset a = {make_set(l), calloc(COUNT, sizeof(uint64_t))};
    return a;
}

static void app_write(aset *s, uint32_t e, uint32_t n, const uint64_t *v)
{
    VkDescriptorImageInfo ii[16];
    VkDescriptorImageInfo *p = n <= 16 ? ii : malloc(n * sizeof(*p));
    for (uint32_t k = 0; k < n; k++) p[k] = (VkDescriptorImageInfo){VK_NULL_HANDLE, (VkImageView)(uintptr_t)(v ? v[k] : 0), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, s->id, 1, e, n, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, p, NULL, NULL};
    T.dt.vkUpdateDescriptorSets(T.device, 1, &w, 0, NULL);
    for (uint32_t k = 0; k < n; k++) __atomic_store_n(&s->m[e + k], v ? v[k] : 0, __ATOMIC_RELAXED);
    if (p != ii) free(p);
}

static void app_copy(aset *src, uint32_t se, aset *dst, uint32_t de, uint32_t n)
{
    VkCopyDescriptorSet c = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, src->id, 1, se, dst->id, 1, de, n};
    T.dt.vkUpdateDescriptorSets(T.device, 0, NULL, 1, &c);
    memmove(dst->m + de, src->m + se, n * sizeof(uint64_t));
}

static void app_bind(aset *s)
{
    T.dt.vkCmdBindDescriptorSets((VkCommandBuffer)(uintptr_t)0x10, VK_PIPELINE_BIND_POINT_COMPUTE, PL, 0, 1, &s->id, 0, NULL);
}

/* what the driver holds for the app's set (the grown set when it grew) */
static fset *real_of(VkDescriptorSet id)
{
    dg_set *e = find(states[T.id], id);
    return (fset *)(uintptr_t)(e ? e->real : id);
}

/* the driver's set = the model: inside its size exactly, past it only nulls in the model (nothing dropped) */
static long diffs(const aset *s, uint32_t *first)
{
    const fset *f = real_of(s->id);
    long d = 0;
    *first = UINT32_MAX;
    for (uint32_t i = 0; i < COUNT; i++) {
        uint64_t have = i < f->size[1] ? __atomic_load_n(&f->d[1][i], __ATOMIC_RELAXED) : 0;
        if (have != s->m[i]) {
            if (!d) *first = i;
            d++;
        }
    }
    return d;
}

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n)
{
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return (uint32_t)(rng % n);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ 1: random program */

static void step_random(void)
{
    aset cpu = new_aset(Lcpu), cpu2 = new_aset(Lcpu), gpu = new_aset(Lgpu);
    /* vkd3d's zero-fill of cpu (not of cpu2): one null write over the whole count */
    {
        VkDescriptorImageInfo *ii = calloc(COUNT, sizeof(*ii));
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, cpu.id, 1, 0, COUNT, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ii, NULL, NULL};
        T.dt.vkUpdateDescriptorSets(T.device, 1, &w, 0, NULL);
        free(ii);
    }
    long bad = 0, checks = 0;
    uint32_t first = 0;
    const char *where = "";
    int ops = 20000;
    for (int i = 0; i < ops && !bad; i++) {
        uint32_t r = rnd(100), far = rnd(8) == 0; /* 1 in 8 ops reaches anywhere, the rest stay low (as vkd3d's heaps fill) */
        uint32_t lim = far ? COUNT : 20000;
        uint32_t n = 1 + rnd(4), e = rnd(lim - n), e2 = rnd(lim - n);
        uint64_t v[8];
        for (uint32_t k = 0; k < n; k++) v[k] = rnd(5) ? 0x100000ull + rnd(1u << 30) : 0; /* some nulls */
        aset *a = rnd(2) ? &cpu : &cpu2, *b = a == &cpu ? &cpu2 : &cpu;
        if (r < 35) app_write(a, e, n, v);
        else if (r < 70) app_copy(a, e, &gpu, e2, n);
        else if (r < 80) app_copy(&gpu, e, a, e2, n);
        else if (r < 90) app_copy(a, e, b, e2, n);
        else if (r < 93) { /* a null tail: a real descriptor then nulls running past the size */
            uint64_t t[16] = {0x7777000ull + rnd(1000)};
            app_write(a, e, 16 > COUNT - e ? COUNT - e : 16, t);
        } else if (r < 95) { /* two writes and a copy in one call */
            VkDescriptorImageInfo i1 = {VK_NULL_HANDLE, (VkImageView)(uintptr_t)v[0], VK_IMAGE_LAYOUT_GENERAL}, i2 = i1;
            i2.imageView = (VkImageView)(uintptr_t)(v[0] + 1);
            uint32_t e3 = rnd(lim);
            VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, a->id, 1, e, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &i1, NULL, NULL},
                                         {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, gpu.id, 1, e2, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &i2, NULL, NULL}};
            VkCopyDescriptorSet c = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, b->id, 1, e3, a->id, 1, e3 ^ 1, 1};
            if ((e3 ^ 1) >= COUNT) c.dstArrayElement = e3;
            T.dt.vkUpdateDescriptorSets(T.device, 2, w, 1, &c);
            a->m[e] = v[0];
            gpu.m[e2] = v[0] + 1;
            a->m[c.dstArrayElement] = b->m[e3]; /* writes first, then copies */
        } else if (r < 96 && i > ops / 2) app_bind(a);
        else app_write(&gpu, e, n, v);
        if (i % 500 == 499 || i == ops - 1) {
            checks++;
            if ((bad = diffs(&cpu, &first))) where = "cpu (null-filled)";
            else if ((bad = diffs(&cpu2, &first))) where = "cpu2 (not null-filled)";
            else if ((bad = diffs(&gpu, &first))) where = "gpu";
        }
    }
    dg_set *e1 = find(states[T.id], cpu.id), *e2 = find(states[T.id], cpu2.id);
    step(!bad && !err_dead && !err_range && e1 && e2 && checks >= 40,
         "random program: %ld checks, differences %ld (%s, first at %u), dead %ld, out of range %ld; cpu holds %u, cpu2 %u of %u", checks, bad,
         where, first, err_dead, err_range, e1 ? e1->cap : 0, e2 ? e2->cap : 0, COUNT);
}

/* ------------------------------------------------------------------ 2: race */

#define RROUNDS 8
#define RPER 4096u /* elements per copier per round: 4 x 4096 = the small size, each written once (a lost write stays lost) */
static aset RC[RROUNDS], RC2[RROUNDS], RG[RROUNDS], RG2[RROUNDS];
static pthread_barrier_t rbar;

static void *copier(void *p)
{
    vkb_srv_tl.table = &T;
    int k = (int)(intptr_t)p;
    for (int r = 0; r < RROUNDS; r++) {
        pthread_barrier_wait(&rbar);
        for (uint32_t i = 0; i < RPER; i++) {
            uint32_t e = (uint32_t)k * RPER + i;
            uint64_t v = 0x1000000ull * (uint64_t)(k + 1) + 0x10000ull * (uint64_t)r + i;
            app_write(&RC[r], e, 1, &v); /* models: each thread owns its elements */
            app_copy(&RC[r], e, &RG[r], e, 1);
            app_copy(&RC2[r], e, &RG2[r], e, 1);
        }
    }
    return NULL;
}

static void *grower_t(void *p)
{
    (void)p;
    vkb_srv_tl.table = &T;
    for (int r = 0; r < RROUNDS; r++) {
        pthread_barrier_wait(&rbar);
        struct timespec ts = {0, 50000};
        for (uint32_t e = 16384; e < COUNT; e *= 2) { /* 16384 -> 32768 -> ... -> 262144 while the copiers write */
            nanosleep(&ts, NULL);
            uint64_t v = 0xabc000ull + e + (uint64_t)r;
            app_write(&RC[r], e + 5, 1, &v);
        }
    }
    return NULL;
}

static void *binder_t(void *p)
{
    (void)p;
    vkb_srv_tl.table = &T;
    for (int r = 0; r < RROUNDS; r++) {
        pthread_barrier_wait(&rbar);
        struct timespec ts = {0, 150000};
        nanosleep(&ts, NULL);
        app_bind(&RC2[r]); /* grown whole while the copiers copy from it */
    }
    return NULL;
}

static void step_race(void)
{
    for (int r = 0; r < RROUNDS; r++) {
        RC[r] = new_aset(Lcpu), RC2[r] = new_aset(Lcpu), RG[r] = new_aset(Lgpu), RG2[r] = new_aset(Lgpu);
        for (uint32_t e = 0; e < 4 * RPER; e++) {
            uint64_t v = 0x55000000ull + 0x100000ull * (uint64_t)r + e;
            app_write(&RC2[r], e, 1, &v);
        }
    }
    long d0 = err_dead, r0 = err_range;
    fake_slow = 1;
    pthread_barrier_init(&rbar, NULL, 6);
    pthread_t th[6];
    for (int k = 0; k < 4; k++) pthread_create(&th[k], NULL, copier, (void *)(intptr_t)k);
    pthread_create(&th[4], NULL, grower_t, NULL);
    pthread_create(&th[5], NULL, binder_t, NULL);
    for (int k = 0; k < 6; k++) pthread_join(th[k], NULL);
    pthread_barrier_destroy(&rbar);
    fake_slow = 0;
    long a = 0, b = 0, c = 0, d = 0;
    uint32_t f = 0, f1 = UINT32_MAX;
    int grown = 0, whole = 0;
    for (int r = 0; r < RROUNDS; r++) {
        a += diffs(&RC[r], &f), f1 = f1 == UINT32_MAX ? f : f1;
        b += diffs(&RG[r], &f), c += diffs(&RC2[r], &f), d += diffs(&RG2[r], &f);
        dg_set *e1 = find(states[T.id], RC[r].id), *e2 = find(states[T.id], RC2[r].id);
        grown += e1 && e1->cap == COUNT;
        whole += e2 && e2->full && real_of(RC2[r].id)->size[1] == COUNT;
    }
    step(!a && !b && !c && !d && err_dead == d0 && err_range == r0 && grown == RROUNDS && whole == RROUNDS,
         "race (%d rounds: 4 copiers, a grower, a binder): differences %ld/%ld/%ld/%ld (first lost write at %u), dead %ld, out of range %ld; "
         "grown %d, bound whole %d of %d", RROUNDS, a, b, c, d, f1, err_dead - d0, err_range - r0, grown, whole, RROUNDS);
}

/* ------------------------------------------------------------------ 3: cost per call */

static double bench(int layer, int kind, aset *cpu, aset *gpu, uint32_t n)
{
    PFN_vkUpdateDescriptorSets up = layer ? T.dt.vkUpdateDescriptorSets : f_update;
    VkDescriptorSet cpu_real = (VkDescriptorSet)(uintptr_t)real_of(cpu->id); /* "off": the driver's own sets */
    if (kind == 4) kind = 2; /* c-grown: c-cpu from a set that grew (cpu is the grown one here) */
    VkDescriptorSet c = layer ? cpu->id : cpu_real;
    VkDescriptorImageInfo ii = {VK_NULL_HANDLE, (VkImageView)(uintptr_t)0x4242, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, kind == 0 ? gpu->id : c, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii,
                              NULL, NULL};
    VkCopyDescriptorSet cp[4];
    for (int k = 0; k < 4; k++) cp[k] = (VkCopyDescriptorSet){VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, c, 1, 0, gpu->id, 1, 0, 1};
    double t0 = now_s();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e = i & 8191u;
        if (kind <= 1) {
            w.dstArrayElement = e;
            up(T.device, 1, &w, 0, NULL);
        } else if (kind == 2) {
            cp[0].srcArrayElement = cp[0].dstArrayElement = e;
            up(T.device, 0, NULL, 1, cp);
        } else {
            for (int k = 0; k < 4; k++) cp[k].srcArrayElement = cp[k].dstArrayElement = (e + 2048u * k) & 8191u;
            up(T.device, 0, NULL, 4, cp);
        }
    }
    return (now_s() - t0) * 1e9 / n;
}

static void step_cost(void)
{
    aset cpu = new_aset(Lcpu), gpu = new_aset(Lgpu);
    for (uint32_t e = 0; e < 8192; e++) {
        uint64_t v = 0x66000000ull + e;
        app_write(&cpu, e, 1, &v);
    }
    const char *env = getenv("DGU_MAX_NS");
    double lim = env && *env ? atof(env) : 8.0;
    aset grown = new_aset(Lcpu);
    for (uint32_t e = 0; e < 8192; e++) {
        uint64_t v = 0x67000000ull + e;
        app_write(&grown, e, 1, &v);
    }
    { /* grown to 32768 by a write past its size: its driver set is another now (vkd3d's big CPU heap after its first growths) */
        uint64_t v = 0x68000000ull;
        app_write(&grown, 20000, 1, &v);
    }
    const char *names[5] = {"w-gpu", "w-cpu", "c-cpu", "c-cpu4", "c-grown"};
    uint32_t n = 2000000;
    for (int kind = 0; kind < 5; kind++) {
        double off = 1e9, on = 1e9;
        for (int rep = 0; rep < 5; rep++) { /* best of 5, alternating */
            aset *src = kind == 4 ? &grown : &cpu;
            double a = bench(0, kind, src, &gpu, n), b = bench(1, kind, src, &gpu, n);
            if (a < off) off = a;
            if (b < on) on = b;
        }
        double extra = on - off, max = kind == 0 ? lim / 2 : kind == 3 ? lim * 2 : lim;
        printf("COST %s driver %.1f ns/call, with VKBRIDGE_DESC_GROW %.1f ns/call: +%.1f ns (bound %.1f)\n", names[kind], off, on, extra, max);
        step(extra <= max && !err_dead && !err_range, "%s: +%.1f ns per call over the driver's %.1f (bound %.1f)", names[kind], extra, off, max);
    }
}

int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : "123";
    setenv("VKBRIDGE_DESC_GROW", "1", 1);
    T.id = 7;
    vkb_srv_tl.table = &T;
    T.device = (VkDevice)(uintptr_t)0x1;
    vkb_dispatch *dt = &T.dt;
    dt->vkCreateDescriptorSetLayout = f_create_dsl;
    dt->vkDestroyDescriptorSetLayout = f_destroy_dsl;
    dt->vkCreatePipelineLayout = f_create_pl;
    dt->vkCreateDescriptorPool = f_create_pool;
    dt->vkDestroyDescriptorPool = f_destroy_pool;
    dt->vkResetDescriptorPool = f_reset_pool;
    dt->vkAllocateDescriptorSets = f_allocate;
    dt->vkFreeDescriptorSets = f_free_sets;
    dt->vkUpdateDescriptorSets = f_update;
    dt->vkCmdBindDescriptorSets = f_bind;
    vkb_descgrow_device_init(&T);
    if (!states[T.id] || dt->vkUpdateDescriptorSets == f_update) {
        printf("FAILED: the layer did not install\n");
        return 1;
    }
    Lcpu = make_layout();
    Lgpu = make_layout();
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &Lgpu, 0, NULL};
    T.dt.vkCreatePipelineLayout(T.device, &plci, NULL, &PL);
    if (strchr(only, '1')) step_random();
    if (strchr(only, '2')) step_race();
    if (strchr(only, '3')) step_cost();
    if (failures) printf("FAILED: %d of %d\n", failures, steps);
    else printf("OK: %d steps\n", steps);
    return failures != 0;
}
