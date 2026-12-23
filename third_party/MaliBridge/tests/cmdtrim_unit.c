/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * cmdtrim_unit: idle command pools trimmed while memory is tight (server/server_cmdtrim.c) on its own,
 * over a mock driver that counts vkTrimCommandPool per pool and flags any trim of a pool in use (a command
 * buffer of it between begin and end, an allocate/free/reset of it in the driver, a begin while it is trimmed,
 * a pool already destroyed). The server's environment, log and memory readers stubbed.
 *   1  8 pools, 2 command buffers each, recorded and reset, idle: one tick while tight trims each once, says
 *      so with the driver's GPU pages before and after (mocked: 1 MB per trim);
 *   2  a second tick: nothing (once per idle period); a tick while not tight after a use: nothing;
 *   3  a pool with a command buffer begun and not ended is never trimmed; ended, it is; a pool reset or a
 *      command buffer freed while recording ends that recording; a vkResetCommandBuffer too;
 *   4  VKBRIDGE_CMDPOOL_TRIM_IDLE_MS=60000: a pool used just now is not trimmed;
 *   5  a destroyed pool is never trimmed; the device's teardown puts its entry points back, notes gone;
 *   6  4 threads recording, resetting, allocating and freeing on 8 pools for 1.5 s while the memory thread's
 *      tick runs without a pause: trims happen, none of a pool in use;
 *   7  VKBRIDGE_CMDPOOL_TRIM=2: nothing trimmed, the would-be count said; =0: nothing wrapped.
 * Prints "OK: ..." / "FAILED: ..." last. host/Makefile builds it; host/cmdtrim_test.sh runs it.
 */
#include "../server/server_cmdtrim.c"

#include <stdarg.h>
#include <unistd.h>

/* ---- stubs ---- */
static const char *env_mode, *env_idle;
const char *vkb_srv_env_global(const char *name)
{
    if (!strcmp(name, "VKBRIDGE_CMDPOOL_TRIM")) return env_mode;
    if (!strcmp(name, "VKBRIDGE_CMDPOOL_TRIM_IDLE_MS")) return env_idle;
    return NULL;
}
static __thread vkb_srv_table *cur;
vkb_srv_table *vkb_srv_current_table(void) { return cur; }
void vkb_srv_set_current_table(vkb_srv_table *t) { cur = t; }
static long gpu_kb = 500 * 1024;
long vkb_hk_gpu_kb(void) { return __atomic_load_n(&gpu_kb, __ATOMIC_RELAXED); }
uint64_t vkb_memavail_kb(void) { return 1500 * 1024; }
uint64_t vkb_memtotal_mb(void) { return 12000; }
static char last_log[1024];
static int quiet;
void vkb_log(int level, const char *fmt, ...)
{
    (void)level;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_log, sizeof(last_log), fmt, ap);
    va_end(ap);
    if (!quiet) fprintf(stderr, "  log: %s\n", last_log);
}

/* ---- mock driver ---- */
#define NP 8
#define NCB 2
typedef struct {
    int alive;
    int rec;    /* its command buffers between begin and end (the mock's own count) */
    int in_call;
    int in_trim;
    int trims;
    int gen; /* resets: a reset ends its command buffers' recordings */
} mpool;
typedef struct { int pool; int rec; int gen; } mcb;
#define LIVE(c) ((c)->rec && (c)->gen == mp[(c)->pool].gen)
static mpool mp[NP + 1];
static int violations;
static char vwhy[256];
static VkDevice DEV = (VkDevice)(uintptr_t)0xd0d0;

static int pidx(VkCommandPool p) { return (int)((uintptr_t)p >> 4) - 1; }
static VkCommandPool phandle(int i) { return (VkCommandPool)(uintptr_t)((i + 1) << 4); }
static void violation(const char *what, int i)
{
    if (__atomic_add_fetch(&violations, 1, __ATOMIC_RELAXED) == 1) snprintf(vwhy, sizeof(vwhy), "%s (pool %d)", what, i);
}
static int ld(const int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void add(int *p, int v) { __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL); }

static VKAPI_ATTR VkResult VKAPI_CALL m_CreateCommandPool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *p)
{
    int i = (int)ci->queueFamilyIndex; /* the test's pool number */
    mp[i].alive = 1;
    *p = phandle(i);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a)
{
    int i = pidx(p);
    if (ld(&mp[i].in_trim)) violation("destroyed while trimmed", i);
    mp[i].alive = 0;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_ResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f)
{
    int i = pidx(p);
    add(&mp[i].in_call, 1);
    if (ld(&mp[i].in_trim)) violation("reset while trimmed", i);
    usleep(20);
    mp[i].gen++;
    __atomic_store_n(&mp[i].rec, 0, __ATOMIC_RELEASE);
    add(&mp[i].in_call, -1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_TrimCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolTrimFlags f)
{
    int i = pidx(p);
    if (i < 0 || i > NP || !mp[i].alive) {
        violation("trim of a destroyed pool", i);
        return;
    }
    add(&mp[i].in_trim, 1);
    if (ld(&mp[i].rec) > 0) violation("trim while a command buffer records", i);
    if (ld(&mp[i].in_call) > 0) violation("trim during a pool call", i);
    if (cur == NULL) violation("trim without the device's table current", i);
    usleep(30);
    if (ld(&mp[i].rec) > 0) violation("a command buffer begun during the trim", i);
    add(&mp[i].in_trim, -1);
    add(&mp[i].trims, 1);
    __atomic_sub_fetch(&gpu_kb, 1024, __ATOMIC_RELAXED);
}
static VKAPI_ATTR VkResult VKAPI_CALL m_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *cbs)
{
    int i = pidx(ai->commandPool);
    add(&mp[i].in_call, 1);
    if (ld(&mp[i].in_trim)) violation("allocate while trimmed", i);
    for (uint32_t k = 0; k < ai->commandBufferCount; k++) {
        mcb *c = calloc(1, sizeof(*c));
        c->pool = i;
        cbs[k] = (VkCommandBuffer)c;
    }
    usleep(10);
    add(&mp[i].in_call, -1);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_FreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cbs)
{
    int i = pidx(p);
    add(&mp[i].in_call, 1);
    if (ld(&mp[i].in_trim)) violation("free while trimmed", i);
    for (uint32_t k = 0; k < n; k++) {
        mcb *c = (mcb *)cbs[k];
        if (LIVE(c)) add(&mp[i].rec, -1);
        free(c);
    }
    add(&mp[i].in_call, -1);
}
static VKAPI_ATTR VkResult VKAPI_CALL m_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    mcb *c = (mcb *)cb;
    if (ld(&mp[c->pool].in_trim)) violation("cb reset while trimmed", c->pool);
    if (LIVE(c)) add(&mp[c->pool].rec, -1);
    c->rec = 0;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    mcb *c = (mcb *)cb;
    if (ld(&mp[c->pool].in_trim)) violation("begin while trimmed", c->pool);
    if (!LIVE(c)) add(&mp[c->pool].rec, 1);
    c->rec = 1, c->gen = mp[c->pool].gen;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL m_EndCommandBuffer(VkCommandBuffer cb)
{
    mcb *c = (mcb *)cb;
    if (ld(&mp[c->pool].in_trim)) violation("end while trimmed", c->pool);
    usleep(5); /* the last recorded commands */
    if (LIVE(c)) add(&mp[c->pool].rec, -1);
    c->rec = 0;
    return VK_SUCCESS;
}

static int fails, steps;
static void step(int ok, const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    steps++;
    if (!ok) fails++;
    printf("  %s %s\n", ok ? "ok  " : "FAIL", b);
}

static vkb_srv_table *tab;
static VkCommandBuffer cbs[NP + 1][NCB];

static void fresh(const char *mode, const char *idle)
{
    if (tab) vkb_cmdtrim_device_destroy(tab), free(tab);
    memset(mp, 0, sizeof(mp));
    g_mode = -1;
    g_rounds = g_trims = 0;
    env_mode = mode, env_idle = idle;
    tab = calloc(1, sizeof(*tab));
    tab->device = DEV;
    vkb_dispatch *r = &tab->real;
    r->vkCreateCommandPool = m_CreateCommandPool, r->vkDestroyCommandPool = m_DestroyCommandPool;
    r->vkResetCommandPool = m_ResetCommandPool, r->vkTrimCommandPool = m_TrimCommandPool;
    r->vkAllocateCommandBuffers = m_AllocateCommandBuffers, r->vkFreeCommandBuffers = m_FreeCommandBuffers;
    r->vkResetCommandBuffer = m_ResetCommandBuffer, r->vkBeginCommandBuffer = m_BeginCommandBuffer;
    r->vkEndCommandBuffer = m_EndCommandBuffer;
    vkb_cmdtrim_device_init(tab);
}
static vkb_dispatch *D(void) { return &tab->real; }
static void make_pools(void)
{
    for (int i = 0; i < NP; i++) {
        VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, (uint32_t)i};
        VkCommandPool p;
        D()->vkCreateCommandPool(DEV, &ci, NULL, &p);
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, p, VK_COMMAND_BUFFER_LEVEL_PRIMARY, NCB};
        D()->vkAllocateCommandBuffers(DEV, &ai, cbs[i]);
    }
}
static void record(int i)
{
    for (int k = 0; k < NCB; k++) {
        D()->vkBeginCommandBuffer(cbs[i][k], NULL);
        D()->vkEndCommandBuffer(cbs[i][k]);
    }
}
static int trims(int i) { return ld(&mp[i].trims); }
static int total(void)
{
    int n = 0;
    for (int i = 0; i < NP; i++) n += trims(i);
    return n;
}

/* ---- 6: threads ---- */
static int stop; /* atomic */
static void *worker(void *arg)
{
    int w = (int)(intptr_t)arg;
    unsigned s = 1234u + (unsigned)w;
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        int i = w * 2 + (int)(rand_r(&s) % 2); /* this thread's two pools (a pool is externally synchronised by its app) */
        int k = (int)(rand_r(&s) % NCB);
        int what = (int)(rand_r(&s) % 10);
        if (what < 6) {
            D()->vkBeginCommandBuffer(cbs[i][k], NULL);
            usleep(40 + rand_r(&s) % 80);
            D()->vkEndCommandBuffer(cbs[i][k]);
        } else if (what < 7) {
            D()->vkBeginCommandBuffer(cbs[i][k], NULL);
            usleep(30);
            D()->vkResetCommandPool(DEV, phandle(i), 0); /* recording ended by the pool's reset */
        } else if (what < 8) {
            D()->vkBeginCommandBuffer(cbs[i][k], NULL);
            D()->vkResetCommandBuffer(cbs[i][k], 0);
        } else if (what < 9) {
            D()->vkFreeCommandBuffers(DEV, phandle(i), 1, &cbs[i][k]);
            VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, phandle(i), VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            D()->vkAllocateCommandBuffers(DEV, &ai, &cbs[i][k]);
        } else {
            usleep(200 + rand_r(&s) % 400); /* idle a moment */
        }
    }
    return NULL;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* 1 */
    fresh(NULL, "0");
    int wrapped = D()->vkBeginCommandBuffer != m_BeginCommandBuffer && D()->vkTrimCommandPool != m_TrimCommandPool;
    make_pools();
    for (int i = 0; i < NP; i++) record(i), D()->vkResetCommandPool(DEV, phandle(i), 0);
    unsigned n1 = vkb_cmdtrim_tick(1);
    int each = 1;
    for (int i = 0; i < NP; i++) each &= trims(i) == 1;
    int said = strstr(last_log, "trimmed 8 idle pool(s) of 8 alive") && strstr(last_log, "500 -> 492 MB (-8 MB)");
    step(wrapped && n1 == 8 && each && said && !violations, "default on, 8 idle pools while tight: %u trimmed, once each %d, said %d: %.200s", n1, each, said,
         last_log);
    /* 2 */
    unsigned n2 = vkb_cmdtrim_tick(1);
    record(3);
    unsigned n2b = vkb_cmdtrim_tick(0);
    step(n2 == 0 && n2b == 0 && total() == 8, "again while tight: %u; pool 3 used, not tight: %u (trims %d)", n2, n2b, total());
    unsigned n2c = vkb_cmdtrim_tick(1);
    step(n2c == 1 && trims(3) == 2, "pool 3 used then idle, tight: %u trimmed (pool 3 %d times)", n2c, trims(3));
    /* 3 */
    D()->vkBeginCommandBuffer(cbs[0][0], NULL); /* recording, never ended yet */
    record(1);
    unsigned n3 = vkb_cmdtrim_tick(1);
    step(n3 == 1 && trims(0) == 1 && trims(1) == 2 && !violations, "pool 0 recording, pool 1 used: %u trimmed (pool 0 %d, pool 1 %d)", n3, trims(0), trims(1));
    D()->vkEndCommandBuffer(cbs[0][0]);
    unsigned n3b = vkb_cmdtrim_tick(1);
    step(n3b == 1 && trims(0) == 2, "pool 0 ended: %u trimmed (pool 0 %d)", n3b, trims(0));
    D()->vkBeginCommandBuffer(cbs[2][1], NULL);
    unsigned n3c = vkb_cmdtrim_tick(1);
    D()->vkResetCommandPool(DEV, phandle(2), 0);
    unsigned n3d = vkb_cmdtrim_tick(1);
    D()->vkBeginCommandBuffer(cbs[4][0], NULL);
    D()->vkFreeCommandBuffers(DEV, phandle(4), 1, &cbs[4][0]);
    VkCommandBufferAllocateInfo ai4 = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, phandle(4), VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    D()->vkAllocateCommandBuffers(DEV, &ai4, &cbs[4][0]);
    unsigned n3e = vkb_cmdtrim_tick(1);
    D()->vkBeginCommandBuffer(cbs[5][1], NULL);
    D()->vkResetCommandBuffer(cbs[5][1], 0);
    unsigned n3f = vkb_cmdtrim_tick(1);
    step(n3c == 0 && n3d == 1 && n3e == 1 && n3f == 1 && !violations,
         "recording ended by a pool reset (%u then %u), by freeing the cb (%u), by a cb reset (%u)", n3c, n3d, n3e, n3f);
    /* 4 */
    fresh(NULL, "60000");
    make_pools();
    record(0);
    unsigned n4 = vkb_cmdtrim_tick(1);
    step(n4 == 0 && total() == 0, "idle 60 s wanted, used just now: %u trimmed", n4);
    /* 5 */
    fresh(NULL, "0");
    make_pools();
    D()->vkDestroyCommandPool(DEV, phandle(7), NULL);
    unsigned n5 = vkb_cmdtrim_tick(1);
    long live = vkb_cmdtrim_pools();
    vkb_cmdtrim_device_destroy(tab);
    int back = D()->vkBeginCommandBuffer == m_BeginCommandBuffer && D()->vkCreateCommandPool == m_CreateCommandPool &&
               D()->vkTrimCommandPool == m_TrimCommandPool && D()->vkEndCommandBuffer == m_EndCommandBuffer;
    long after = vkb_cmdtrim_pools();
    free(tab), tab = NULL;
    step(n5 == 7 && trims(7) == 0 && live == 7 && back && after == 0 && !violations,
         "pool 7 destroyed: %u trimmed (pool 7 %d), %ld alive; teardown: entry points back %d, %ld alive", n5, trims(7), live, back, after);
    /* 6 */
    fresh(NULL, "0");
    make_pools();
    quiet = 1;
    pthread_t th[4];
    __atomic_store_n(&stop, 0, __ATOMIC_RELEASE);
    for (int w = 0; w < 4; w++) pthread_create(&th[w], NULL, worker, (void *)(intptr_t)w);
    uint64_t end = now_ns() + 1500000000ull;
    unsigned ticks = 0;
    while (now_ns() < end) vkb_cmdtrim_tick(1), ticks++;
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    for (int w = 0; w < 4; w++) pthread_join(th[w], NULL);
    quiet = 0;
    int t6 = total();
    step(t6 >= 50 && !violations, "4 threads on 8 pools for 1.5 s, %u ticks: %d trims, %d of a pool in use%s%s", ticks, t6, violations,
         violations ? ": first " : "", vwhy);
    /* 7 */
    fresh("2", "0");
    make_pools();
    unsigned n7 = vkb_cmdtrim_tick(1);
    int said7 = strstr(last_log, "would trim (log only) 8 idle pool(s)") != NULL;
    step(n7 == 8 && total() == 0 && said7, "VKBRIDGE_CMDPOOL_TRIM=2: %u counted, %d trimmed, said %d", n7, total(), said7);
    fresh("0", "0");
    int plain = D()->vkBeginCommandBuffer == m_BeginCommandBuffer && D()->vkCreateCommandPool == m_CreateCommandPool;
    make_pools();
    unsigned n7b = vkb_cmdtrim_tick(1);
    step(plain && n7b == 0 && total() == 0, "VKBRIDGE_CMDPOOL_TRIM=0: nothing wrapped %d, %u trimmed", plain, n7b);
    if (fails) {
        printf("FAILED: %d of %d steps\n", fails, steps);
        return 1;
    }
    printf("OK: %d steps\n", steps);
    return 0;
}
