/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * divlookup_unit: the divisor emulation's per-pipeline record lookup (server/server_emu_divisor.c, vkCmdBindPipeline) on its own,
 * over a mock driver that records every call it gets (no Vulkan driver involved). DIVLOOKUP (11-26).
 *   1 equivalence: a seeded program of pipeline creates (plain, dynamic stride, dynamic input, baked divisors 0/2/3 with a
 *     BaseInstance-as-0 variant, library-linked, aliased), destroys, forgets, and command buffers (binds, vertex buffer binds in
 *     both forms, vkCmdSetVertexInputEXT, draws of every kind, resets) is run through the emulation; every driver-side call and
 *     argument is hashed. The hash must equal the one the lookup of 94b7536a produced (chain walk under a mutex, a copy of the
 *     record): the driver sees byte-identical commands. Run with the bind fast path off and on.
 *   2 bench gate: 9000 pipelines each with a record (what vkd3d's dynamic vertex stride gives every one), a bind of a random
 *     one, cache-cold (a 192 MB write sweep between batches of 40 binds); the median per-bind cost must stay under
 *     DIVLOOKUP_GATE_US (default 0.8) microseconds.
 *   3 race: three threads bind (their own command buffers) while a fourth creates and destroys other pipelines; a bind finds
 *     either nothing or exactly the record of its pipeline, a stable pipeline is always found (host/Makefile TSAN=1 runs it
 *     under ThreadSanitizer).
 *   divlookup_unit [--no-bench] [--no-race]
 * Prints "OK: ..." / "FAILED: ..." last. host/Makefile builds it; host/run_tests.sh runs it (step divlookup).
 */
#define _GNU_SOURCE
#include "../server/server_emu_divisor.c"

#include <pthread.h>
#include <stdio.h>
#include <time.h>

/* ------------------------------------------------------------------ stubs of what server_emu_divisor.c calls */
static vkb_srv_table g_dev;
static vkb_emu_device g_e;
static const char *g_env_fast;

void vkb_log(int level, const char *fmt, ...) { (void)level; (void)fmt; }
int vkb_log_level(void) { return 0; }
const char *vkb_srv_env(const char *name) { return !strcmp(name, "VKBRIDGE_BIND_FASTPATH") ? g_env_fast : NULL; }
vkb_emu_device *vkb_emu_cur(void) { return &g_e; }
const vkb_dispatch *vkb_emu_real(void) { return &g_dev.real; }
void vkb_emu_vb_sizes_resolve(vkb_emu_device *e, uint32_t n, const VkBuffer *b, const VkDeviceSize *o, const VkDeviceSize *s)
{
    (void)e; (void)n; (void)b; (void)o; (void)s;
}

void *vkb_emu_chain_take(const void *head, VkStructureType t)
{
    VkBaseOutStructure *prev = (VkBaseOutStructure *)head;
    for (VkBaseOutStructure *s = prev->pNext; s; prev = s, s = s->pNext)
        if (s->sType == t) {
            prev->pNext = s->pNext;
            return s;
        }
    return NULL;
}

static unsigned g_zero_vs_n;
VkShaderModule vkb_emu_shader_zero_base_instance(vkb_emu_device *e, VkDevice device, const VkPipelineShaderStageCreateInfo *vs)
{
    (void)e; (void)device; (void)vs;
    return (VkShaderModule)(uintptr_t)(0xA0000u + 16u * ++g_zero_vs_n);
}

#define NCB 64
static void *g_cbstate[NCB];
static pthread_mutex_t g_cblock = PTHREAD_MUTEX_INITIALIZER;
static VkCommandBuffer cbh(unsigned i) { return (VkCommandBuffer)(uintptr_t)(0x1000u + 8u * i); }
void *vkb_emu_cb_gfx(vkb_emu_device *e, VkCommandBuffer cb, size_t size)
{
    (void)e;
    unsigned i = (unsigned)(((uintptr_t)cb - 0x1000u) / 8u);
    pthread_mutex_lock(&g_cblock);
    if (!g_cbstate[i]) g_cbstate[i] = calloc(1, size);
    void *r = g_cbstate[i];
    pthread_mutex_unlock(&g_cblock);
    return r;
}
static void cb_forget_all(void)
{
    for (unsigned i = 0; i < NCB; i++) {
        free(g_cbstate[i]);
        g_cbstate[i] = NULL;
    }
}

/* ------------------------------------------------------------------ the mock driver: every call hashed */
static uint64_t g_h;
static uint64_t g_calls;
static int g_rec;
static void hx(uint64_t v)
{
    if (!g_rec) return;
    for (int i = 0; i < 8; i++) {
        g_h ^= (v >> (8 * i)) & 0xff;
        g_h *= 0x100000001b3ull;
    }
}
static void call(unsigned id)
{
    if (!g_rec) return;
    g_calls++;
    hx(0xC0DE0000u + id);
}

static VKAPI_ATTR void VKAPI_CALL m_BindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    call(1); hx((uintptr_t)cb); hx(bp); hx((uintptr_t)p);
}
static VKAPI_ATTR void VKAPI_CALL m_BindVB(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o)
{
    call(2); hx((uintptr_t)cb); hx(first); hx(n);
    for (uint32_t i = 0; i < n; i++) { hx((uintptr_t)b[i]); hx(o[i]); }
}
static VKAPI_ATTR void VKAPI_CALL m_BindVB2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o,
                                            const VkDeviceSize *s, const VkDeviceSize *st)
{
    call(3); hx((uintptr_t)cb); hx(first); hx(n);
    for (uint32_t i = 0; i < n; i++) {
        hx((uintptr_t)b[i]); hx(o[i]);
        hx(s ? s[i] : 0xfeedu); hx(st ? st[i] : 0xfeedu);
    }
}
static VKAPI_ATTR void VKAPI_CALL m_SetVI(VkCommandBuffer cb, uint32_t nb, const VkVertexInputBindingDescription2EXT *bd, uint32_t na,
                                          const VkVertexInputAttributeDescription2EXT *ad)
{
    call(4); hx((uintptr_t)cb); hx(nb); hx(na);
    for (uint32_t i = 0; i < nb; i++) { hx(bd[i].binding); hx(bd[i].stride); hx(bd[i].inputRate); hx(bd[i].divisor); }
    (void)ad;
}
static VKAPI_ATTR void VKAPI_CALL m_Draw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi)
{
    call(5); hx((uintptr_t)cb); hx(vc); hx(ic); hx(fv); hx(fi);
}
static VKAPI_ATTR void VKAPI_CALL m_DrawIndexed(VkCommandBuffer cb, uint32_t xc, uint32_t ic, uint32_t fx, int32_t vo, uint32_t fi)
{
    call(6); hx((uintptr_t)cb); hx(xc); hx(ic); hx(fx); hx((uint32_t)vo); hx(fi);
}
static VKAPI_ATTR void VKAPI_CALL m_DrawInd(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    call(7); hx((uintptr_t)cb); hx((uintptr_t)b); hx(o); hx(n); hx(s);
}
static VKAPI_ATTR void VKAPI_CALL m_DrawIndexedInd(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    call(8); hx((uintptr_t)cb); hx((uintptr_t)b); hx(o); hx(n); hx(s);
}
static VKAPI_ATTR void VKAPI_CALL m_DrawIndCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co,
                                                 uint32_t max, uint32_t s)
{
    call(9); hx((uintptr_t)cb); hx((uintptr_t)b); hx(o); hx((uintptr_t)cbuf); hx(co); hx(max); hx(s);
}
static VKAPI_ATTR void VKAPI_CALL m_DrawIndexedIndCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co,
                                                        uint32_t max, uint32_t s)
{
    call(10); hx((uintptr_t)cb); hx((uintptr_t)b); hx(o); hx((uintptr_t)cbuf); hx(co); hx(max); hx(s);
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a)
{
    (void)d; (void)a;
    call(11); hx((uintptr_t)p);
}
static unsigned g_variant_n;
static VKAPI_ATTR VkResult VKAPI_CALL m_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                const VkAllocationCallbacks *a, VkPipeline *out)
{
    (void)d; (void)c; (void)a;
    call(12); hx(n); hx(ci[0].stageCount); hx(ci[0].pStages[0].module == VK_NULL_HANDLE);
    out[0] = (VkPipeline)(uintptr_t)(0x7e0000000000ull + 0x1000ull * ++g_variant_n);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL m_DestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a)
{
    (void)d; (void)a;
    call(13); hx((uintptr_t)m);
}

static void device_up(int fast)
{
    memset(&g_dev, 0, sizeof(g_dev));
    memset(&g_e, 0, sizeof(g_e));
    g_e.flags = VKB_EMU_DIVISOR;
    g_e.dev = &g_dev;
    g_dev.emu = &g_e;
    g_dev.device = (VkDevice)(uintptr_t)0xDEF0;
    pthread_mutex_init(&g_dev.lock, NULL);
    vkb_dispatch *r = &g_dev.real;
    r->vkCmdBindPipeline = m_BindPipeline;
    r->vkCmdBindVertexBuffers = m_BindVB;
    r->vkCmdBindVertexBuffers2 = m_BindVB2;
    r->vkCmdSetVertexInputEXT = m_SetVI;
    r->vkCmdDraw = m_Draw;
    r->vkCmdDrawIndexed = m_DrawIndexed;
    r->vkCmdDrawIndirect = m_DrawInd;
    r->vkCmdDrawIndexedIndirect = m_DrawIndexedInd;
    r->vkCmdDrawIndirectCount = m_DrawIndCount;
    r->vkCmdDrawIndexedIndirectCount = m_DrawIndexedIndCount;
    r->vkDestroyPipeline = m_DestroyPipeline;
    r->vkCreateGraphicsPipelines = m_CreateGraphicsPipelines;
    r->vkDestroyShaderModule = m_DestroyShaderModule;
    g_env_fast = fast ? "1" : NULL;
    vkb_emu_divisor_install(&g_dev);
}
static void device_down(void)
{
    vkb_emu_divisor_uninstall(&g_dev);
    cb_forget_all();
}

/* a driver handle looks like a heap pointer: 16-byte aligned, a few hundred bytes apart */
static VkPipeline ph_n(uint32_t n) { return (VkPipeline)(uintptr_t)(0x7f1234500000ull + 0x140ull * n); }

/* ------------------------------------------------------------------ pipeline kinds, made through the layer's own hooks */
enum { K_PLAIN, K_DSTRIDE, K_DINPUT, K_DIV0, K_DIV2, K_DIV3, K_LIB, K_DSTRIDE_DIV2 };

static VkPipeline make_pipe(unsigned kind, uint32_t n, VkPipeline lib)
{
    VkVertexInputBindingDescription bd[2] = {{0, 16, VK_VERTEX_INPUT_RATE_VERTEX}, {1, 32, VK_VERTEX_INPUT_RATE_INSTANCE}};
    VkVertexInputBindingDivisorDescription dv = {1, kind == K_DIV0 ? 0u : kind == K_DIV3 ? 3u : 2u};
    VkPipelineVertexInputDivisorStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO, NULL, 1, &dv};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 2, bd, 0, NULL};
    if (kind == K_DIV0 || kind == K_DIV2 || kind == K_DIV3 || kind == K_DSTRIDE_DIV2) vi.pNext = &ds;
    VkDynamicState dyn[2];
    VkPipelineDynamicStateCreateInfo dsi = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 0, dyn};
    if (kind == K_DSTRIDE || kind == K_DSTRIDE_DIV2) dyn[dsi.dynamicStateCount++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
    if (kind == K_DINPUT) dyn[dsi.dynamicStateCount++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
    VkPipelineShaderStageCreateInfo st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT,
                                          (VkShaderModule)(uintptr_t)0x5555, "main", NULL};
    VkPipelineLibraryCreateInfoKHR li = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, NULL, 1, &lib};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 1;
    ci.pStages = &st;
    ci.pVertexInputState = &vi;
    if (dsi.dynamicStateCount) ci.pDynamicState = &dsi;
    if (kind == K_LIB) ci.pNext = &li;
    div_info info;
    vkb_emu_divisor_pipeline(&g_e, g_dev.device, &ci, &info);
    VkPipeline p = ph_n(n);
    vkb_emu_divisor_created(&g_e, g_dev.device, VK_NULL_HANDLE, &ci, p, &info);
    return p;
}

/* ------------------------------------------------------------------ 1 equivalence */
static uint64_t rs;
static uint32_t rnd(void)
{
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
    return (uint32_t)(rs >> 11);
}

#define NP 300
static uint64_t program(uint64_t seed, int fast)
{
    rs = seed * 0x9E3779B97F4A7C15ull | 1;
    g_variant_n = 0;
    g_zero_vs_n = 0;
    g_h = 0xcbf29ce484222325ull;
    g_calls = 0;
    device_up(fast);
    g_rec = 1;
    VkPipeline pipes[NP + 40];
    int alive[NP + 40] = {0};
    unsigned np = 0;
    /* before any record: binds of pipelines the layer never saw and draws (the fast path's idle case) */
    for (unsigned op = 0; op < 24; op++) {
        VkCommandBuffer cb = cbh(50 + op % 4);
        vkb_emu_gfx_bind_pipeline(&g_e, cb, ph_n(7000 + rnd() % 9));
        g_dev.dt.vkCmdDraw(cb, 3, 1 + rnd() % 3, 0, 0);
        g_dev.dt.vkCmdDrawIndexed(cb, 6, 2, 0, 0, 0);
    }
    for (; np < NP; np++) {
        unsigned kind = rnd() % 8;
        VkPipeline lib = np ? pipes[rnd() % np] : ph_n(9999);
        pipes[np] = make_pipe(kind, np, lib);
        alive[np] = 1;
        if (rnd() % 11 == 0) { /* an alias of the one before (dual-source's first pass) */
            VkPipeline v = ph_n(NP + np);
            vkb_emu_divisor_alias(&g_e, v, pipes[np]);
            if (rnd() % 2) vkb_emu_divisor_forget(&g_e, v);
        }
    }
    for (unsigned i = 0; i < np; i++)
        if (rnd() % 8 == 0) {
            g_dev.dt.vkDestroyPipeline(g_dev.device, pipes[i], NULL);
            alive[i] = 0;
        }
    for (unsigned c = 0; c < 40; c++) {
        VkCommandBuffer cb = cbh(c % NCB);
        if (c % 7 == 3) vkb_emu_gfx_reset(vkb_emu_cb_gfx(&g_e, cb, sizeof(gfx_state)));
        for (unsigned op = 0; op < 80; op++) {
            unsigned w = rnd() % 16;
            if (w < 4) {
                VkPipeline p = rnd() % 9 == 0 ? ph_n(5000 + rnd() % 50) : pipes[rnd() % np]; /* now and then one we never saw */
                vkb_emu_gfx_bind_pipeline(&g_e, cb, p);
            } else if (w < 6) {
                VkBuffer b[3] = {(VkBuffer)(uintptr_t)(0x9000 + rnd() % 16), (VkBuffer)(uintptr_t)(0x9100 + rnd() % 16), (VkBuffer)(uintptr_t)0x9200};
                VkDeviceSize o[3] = {16u * (rnd() % 64), 16u * (rnd() % 64), 0};
                g_dev.dt.vkCmdBindVertexBuffers(cb, rnd() % 2, 1 + rnd() % 2, b, o);
            } else if (w < 8) {
                VkBuffer b[3] = {(VkBuffer)(uintptr_t)(0x9300 + rnd() % 16), (VkBuffer)(uintptr_t)(0x9400 + rnd() % 16), (VkBuffer)(uintptr_t)0x9500};
                VkDeviceSize o[3] = {16u * (rnd() % 64), 16u * (rnd() % 64), 0};
                VkDeviceSize sz[3] = {VK_WHOLE_SIZE, 4096u + 16u * (rnd() % 100), 8192};
                VkDeviceSize stv[3] = {16, 8u * (1 + rnd() % 8), 32};
                g_dev.dt.vkCmdBindVertexBuffers2(cb, rnd() % 2, 1 + rnd() % 2, b, o, rnd() % 3 ? sz : NULL, stv);
            } else if (w < 9) {
                VkVertexInputBindingDescription2EXT bd[2] = {{VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, NULL, 0, 16, VK_VERTEX_INPUT_RATE_VERTEX, 1},
                                                              {VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, NULL, 1, 8u * (1 + rnd() % 8),
                                                               VK_VERTEX_INPUT_RATE_INSTANCE, rnd() % 4}};
                g_dev.dt.vkCmdSetVertexInputEXT(cb, 2, bd, 0, NULL);
            } else if (w < 12) {
                static const uint32_t ics[] = {0, 1, 2, 5, 7, 12};
                g_dev.dt.vkCmdDraw(cb, 3 + rnd() % 30, ics[rnd() % 6], rnd() % 4, rnd() % 3 ? 0 : rnd() % 5);
            } else if (w < 14) {
                static const uint32_t ics[] = {0, 1, 3, 4, 9};
                g_dev.dt.vkCmdDrawIndexed(cb, 3 * (1 + rnd() % 10), ics[rnd() % 5], rnd() % 3, (int32_t)(rnd() % 7) - 3, rnd() % 3 ? 0 : rnd() % 4);
            } else {
                VkBuffer b = (VkBuffer)(uintptr_t)0x9900, cn = (VkBuffer)(uintptr_t)0x9910;
                switch (rnd() % 4) {
                case 0: g_dev.dt.vkCmdDrawIndirect(cb, b, 64, 2, 16); break;
                case 1: g_dev.dt.vkCmdDrawIndexedIndirect(cb, b, 64, 2, 20); break;
                case 2: g_dev.dt.vkCmdDrawIndirectCount(cb, b, 0, cn, 0, 4, 16); break;
                default: g_dev.dt.vkCmdDrawIndexedIndirectCount(cb, b, 0, cn, 0, 4, 20); break;
                }
            }
        }
    }
    for (unsigned i = 0; i < np; i++)
        if (alive[i] && rnd() % 3 == 0) g_dev.dt.vkDestroyPipeline(g_dev.device, pipes[i], NULL);
    g_rec = 0;
    uint64_t h = g_h;
    device_down();
    return h;
}

/* what 94b7536a (the 256-bucket chain under a mutex, a 296-byte copy per bind) produced for these seeds; fast path off / on */
static const uint64_t GOLD_OFF[3] = {0xc1eaa51d58c6ff3eull, 0x19e38ba18aff86d4ull, 0xadcad017babfc08eull};
static const uint64_t GOLD_ON[3] = {0xc1eaa51d58c6ff3eull, 0x19e38ba18aff86d4ull, 0xadcad017babfc08eull};

static int fails, checks;
static void check(int ok, const char *what)
{
    checks++;
    if (!ok) fails++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

static void equivalence(void)
{
    for (int fast = 0; fast < 2; fast++)
        for (int s = 0; s < 3; s++) {
            uint64_t h = program(1 + (uint64_t)s * 7, fast), want = fast ? GOLD_ON[s] : GOLD_OFF[s];
            char msg[160];
            snprintf(msg, sizeof msg, "equivalence: seed %d fast path %s: driver calls %llu hash 0x%016llx (want 0x%016llx)", s, fast ? "on" : "off",
                     (unsigned long long)g_calls, (unsigned long long)h, (unsigned long long)want);
            if (getenv("DIVLOOKUP_PRINT_GOLD")) printf("GOLD fast=%d seed=%d 0x%016llxull\n", fast, s, (unsigned long long)h);
            check(h == want, msg);
        }
}

/* ------------------------------------------------------------------ 2 bench gate */
static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}
static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

#define BENCH_P 9000
#define SWEEP_MB 192
#define BATCH 40
#define BATCHES 120
static void bench(void)
{
    device_up(0);
    for (uint32_t i = 0; i < BENCH_P; i++) {
        div_info info;
        memset(&info, 0, sizeof(info));
        info.dynamic_stride = 1;
        info.dynamic_input = i % 50 == 0; /* ER turns its fast path off: some pipelines have dynamic input */
        vkb_emu_divisor_created(&g_e, g_dev.device, VK_NULL_HANDLE, NULL, ph_n(i), &info);
    }
    size_t sw = (size_t)SWEEP_MB << 20;
    volatile unsigned char *buf = malloc(sw);
    memset((void *)buf, 1, sw);
    static uint32_t seq[BATCHES][BATCH];
    rs = 0x1234567;
    for (int b = 0; b < BATCHES; b++)
        for (int k = 0; k < BATCH; k++) seq[b][k] = rnd() % BENCH_P;
    VkCommandBuffer cb = cbh(0);
    vkb_emu_cb_gfx(&g_e, cb, sizeof(gfx_state));
    static double per[BATCHES];
    unsigned char sink = 0;
    for (int b = 0; b < BATCHES; b++) {
        for (size_t i = 0; i < sw; i += 64) buf[i] = (unsigned char)(buf[i] + 1);
        sink ^= buf[(size_t)b * 4096];
        double t0 = now_us();
        for (int k = 0; k < BATCH; k++) vkb_emu_gfx_bind_pipeline(&g_e, cb, ph_n(seq[b][k]));
        per[b] = (now_us() - t0) / BATCH;
    }
    qsort(per, BATCHES, sizeof(double), cmpd);
    double med = per[BATCHES / 2], p10 = per[BATCHES / 10], p90 = per[BATCHES * 9 / 10];
    const char *g = getenv("DIVLOOKUP_GATE_US");
    double gate = g ? atof(g) : 0.8;
    char msg[200];
    snprintf(msg, sizeof msg, "bench: %d pipelines with records, cold binds: median %.3f us/bind (p10 %.3f, p90 %.3f), gate < %.2f us (sink %u)", BENCH_P, med,
             p10, p90, gate, sink);
    check(med < gate, msg);
    free((void *)buf);
    device_down();
}

/* ------------------------------------------------------------------ 3 race */
#define STABLE 500
#define CHURN 256
static const div_info *bound_info(const gfx_state *g)
{
#ifdef DIV_PIPE_REF
    return g->pipe_ref;
#else
    return &g->pipe;
#endif
}
static int zero_info(const div_info *i)
{
    static const div_info z;
    return !i || !memcmp(i, &z, sizeof z);
}
/* the record a churn pipeline n carries while it exists: dynamic stride / input by parity, a baked divisor on binding 1 for every third */
static void churn_info(uint32_t n, div_info *out)
{
    memset(out, 0, sizeof *out);
    out->dynamic_stride = n % 2 == 0;
    out->dynamic_input = n % 2 == 1;
    if (n % 3 == 0) {
        out->mask = 2;
        out->divisor[1] = 2 + n % 5;
        out->stride[1] = 32;
        out->split = 1;
    }
}
static int g_stop;
static int g_race_bad, g_race_stable_missing;
static uint64_t g_race_binds;
static void *reader(void *arg)
{
    unsigned me = (unsigned)(uintptr_t)arg;
    VkCommandBuffer cb = cbh(1 + me);
    gfx_state *g = vkb_emu_cb_gfx(&g_e, cb, sizeof(gfx_state));
    uint64_t x = 88172645463325252ull + me, n = 0;
    int bad = 0, miss = 0;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        if (x & 1) {
            uint32_t s = (uint32_t)(x >> 8) % STABLE;
            vkb_emu_gfx_bind_pipeline(&g_e, cb, ph_n(s));
            div_info want;
            memset(&want, 0, sizeof want);
            want.dynamic_stride = 1;
            const div_info *got = bound_info(g);
            if (zero_info(got)) miss++;
            else if (got->dynamic_stride != 1 || got->mask || got->dynamic_input) bad++;
        } else {
            uint32_t c = (uint32_t)(x >> 8) % CHURN, hn = 10000 + c;
            vkb_emu_gfx_bind_pipeline(&g_e, cb, ph_n(hn));
            const div_info *got = bound_info(g);
            if (!zero_info(got)) {
                div_info want;
                /* any generation of this handle has this shape: the writer re-makes it the same way */
                churn_info(hn, &want);
                if (got->mask != want.mask || got->dynamic_stride != want.dynamic_stride || got->dynamic_input != want.dynamic_input ||
                    got->divisor[1] != want.divisor[1])
                    bad++;
            }
        }
        n++;
    }
    __atomic_fetch_add(&g_race_bad, bad, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_race_stable_missing, miss, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_race_binds, n, __ATOMIC_RELAXED);
    return NULL;
}
static void *writer(void *arg)
{
    (void)arg;
    uint64_t x = 424242;
    for (int it = 0; it < 120000; it++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        uint32_t hn = 10000 + (uint32_t)(x >> 8) % CHURN;
        if (x & 1) {
            div_info info;
            churn_info(hn, &info);
            vkb_emu_divisor_created(&g_e, g_dev.device, VK_NULL_HANDLE, NULL, ph_n(hn), &info);
        } else {
            g_dev.dt.vkDestroyPipeline(g_dev.device, ph_n(hn), NULL);
        }
        if (it % 4096 == 0) { /* growth under readers: more pipelines in the stable range's neighbourhood */
            for (uint32_t k = 0; k < 3000; k++) {
                div_info info;
                memset(&info, 0, sizeof info);
                info.dynamic_stride = 1;
                vkb_emu_divisor_created(&g_e, g_dev.device, VK_NULL_HANDLE, NULL, ph_n(100000 + (uint32_t)(it / 4096) * 3000 + k), &info);
            }
        }
    }
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    return NULL;
}
static void race(void)
{
    device_up(0);
    for (uint32_t i = 0; i < STABLE; i++) {
        div_info info;
        memset(&info, 0, sizeof info);
        info.dynamic_stride = 1;
        vkb_emu_divisor_created(&g_e, g_dev.device, VK_NULL_HANDLE, NULL, ph_n(i), &info);
    }
    __atomic_store_n(&g_stop, 0, __ATOMIC_RELAXED);
    g_race_bad = g_race_stable_missing = 0;
    g_race_binds = 0;
    pthread_t r[3], w;
    for (unsigned i = 0; i < 3; i++) pthread_create(&r[i], NULL, reader, (void *)(uintptr_t)i);
    pthread_create(&w, NULL, writer, NULL);
    pthread_join(w, NULL);
    for (unsigned i = 0; i < 3; i++) pthread_join(r[i], NULL);
    char msg[160];
    snprintf(msg, sizeof msg, "race: %llu binds against creates/destroys/growth: %d wrong record, %d stable pipelines missed", (unsigned long long)g_race_binds,
             g_race_bad, g_race_stable_missing);
    check(g_race_bad == 0 && g_race_stable_missing == 0, msg);
    device_down();
}

/* ------------------------------------------------------------------ 4 retention: fresh handle values over time, few alive */
static unsigned old_tabs_n(size_t *bytes)
{
    unsigned n = 0;
    *bytes = 0;
    for (const dtab *o = dstate(&g_e)->old_tabs; o; o = o->retired) {
        n++;
        *bytes += sizeof(*o) + (size_t)(o->mask + 1) * sizeof(dslot);
    }
    return n;
}
static void *ret_reader(void *arg)
{
    unsigned me = (unsigned)(uintptr_t)arg;
    VkCommandBuffer cb = cbh(1 + me);
    gfx_state *g = vkb_emu_cb_gfx(&g_e, cb, sizeof(gfx_state));
    unsigned miss = 0;
    uint64_t n = 0;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        vkb_emu_gfx_bind_pipeline(&g_e, cb, ph_n((uint32_t)(n++ % 64)));
        if (zero_info(bound_info(g))) miss++;
    }
    __atomic_fetch_add(&g_race_stable_missing, (int)miss, __ATOMIC_RELAXED);
    return NULL;
}
static void retention(int readers)
{
    enum { LIVE = 64, FRESH = 40000 };
    device_up(0);
    for (uint32_t i = 0; i < LIVE; i++) {
        div_info info;
        memset(&info, 0, sizeof info);
        info.dynamic_stride = 1;
        vkb_emu_divisor_created(&g_e, g_dev.device, VK_NULL_HANDLE, NULL, ph_n(i), &info);
    }
    __atomic_store_n(&g_stop, 0, __ATOMIC_RELAXED);
    g_race_stable_missing = 0;
    pthread_t r[2];
    for (int i = 0; i < readers; i++) pthread_create(&r[i], NULL, ret_reader, (void *)(uintptr_t)i);
    /* a shader-recompiling game: each pipeline gets a handle value not seen before, the previous one is destroyed */
    for (uint32_t k = 0; k < FRESH; k++) {
        div_info info;
        memset(&info, 0, sizeof info);
        info.dynamic_stride = 1;
        vkb_emu_divisor_created(&g_e, g_dev.device, VK_NULL_HANDLE, NULL, ph_n(1000 + k), &info);
        if (k) g_dev.dt.vkDestroyPipeline(g_dev.device, ph_n(1000 + k - 1), NULL);
    }
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < readers; i++) pthread_join(r[i], NULL);
    size_t bytes;
    unsigned n = old_tabs_n(&bytes);
    const dtab *cur = dstate(&g_e)->tab;
    char msg[200];
    snprintf(msg, sizeof msg, "retention (%d readers): %u fresh handles, %d alive: %u replaced tables kept (%zu bytes; current table %u slots), gate <= 4 tables, %d live pipelines missed",
             readers, FRESH, LIVE + 1, n, bytes, cur->mask + 1, g_race_stable_missing);
    check(n <= 4 && g_race_stable_missing == 0, msg);
    device_down();
}

int main(int argc, char **argv)
{
    int do_bench = 1, do_race = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-bench")) do_bench = 0;
        if (!strcmp(argv[i], "--no-race")) do_race = 0;
    }
    equivalence();
    if (do_race) race();
    retention(0);
    if (do_race) retention(2);
    if (do_bench) bench();
    if (fails) printf("FAILED: %d of %d checks\n", fails, checks);
    else printf("OK: %d checks: the driver sees the same commands, a cold bind through 9000 records is under the gate\n", checks);
    return fails != 0;
}
