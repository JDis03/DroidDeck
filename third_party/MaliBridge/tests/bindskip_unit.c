/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * bindskip_unit: client/bindskip.c (VKBRIDGE_SKIP_REDUNDANT_BINDS) on its own, no GPU. Random programs of binds and of the
 * commands that make Vulkan forget them are run twice: as the application means them (every bind applied) and as the
 * bridge sends them (only the binds bindskip did not skip). After every operation, everything the application can rely on
 * must be the same in both: pipelines per bind point, descriptor sets per slot (set, pipeline layout, dynamic offset),
 * vertex buffer bindings, the index buffer. What Vulkan leaves undefined (sets bound with another pipeline layout than a later
 * bind used - judged pessimistically, by layout handle; everything after vkCmdExecuteCommands, a render pass or rendering
 * begin/end, push descriptors for sets) counts as undefined in both. The directed cases pin down what must and must not
 * be skipped, and that the switch, the server's veto and the divisor emulation turn parts off.
 *   bindskip_unit [seed] [iterations]
 */
#define _GNU_SOURCE
#include "vkb_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- stubs of the client halves bindskip.c uses */
void vkb_log(int level, const char *fmt, ...) { (void)level; (void)fmt; }
int vkb_log_level(void) { return 0; }
uint64_t vkb_remote(const void *h) { return (uint64_t)(uintptr_t)h; }
int vkb_cb_begin_is_secondary(const VkCommandBufferBeginInfo *s) { (void)s; return 0; }
uint64_t vkb_frames_presented(void) { return 0; }
void vkb_log_info_always(const char *fmt, ...) { (void)fmt; }
static int knob_on = 1, knob_veto = 0, knob_known = 1;
int vkb_client_knob(int shift, int *known)
{
    *known = knob_known;
    if (shift == VKB_KNOB_SKIP_BINDS_VETO_SHIFT) return knob_veto ? 1 : -1;
    if (shift == VKB_KNOB_SKIP_BINDS_SHIFT) return knob_on ? 1 : 0;
    return -1;
}

#include "../client/bindskip.c"

static int failures, checks;
static void check(int ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL %s\n", what);
    }
}

/* ---- the world */
static vkb_physdev pdev;
static vkb_device dev;
static vkb_cmdbuf cb;
static VkCommandBuffer H = (VkCommandBuffer)&cb;

static void begin(void)
{
    vkb_bs_begin(&cb);
    cb.recording = 1;
}

static void world_init(unsigned emu)
{
    memset(&pdev, 0, sizeof(pdev));
    memset(&dev, 0, sizeof(dev));
    free(cb.bs);
    memset(&cb, 0, sizeof(cb));
    pdev.caps.emu = emu;
    dev.pd = &pdev;
    cb.device = &dev;
    begin();
}

/* ---- the model: state as the application means it, and as the driver gets it */
typedef struct {
    uint8_t valid;
    uint64_t layout, set, dyn;
} mslot;
typedef struct {
    uint8_t valid, has_stride;
    uint64_t buf, off, size, stride;
} mvb;
typedef struct {
    uint64_t pipe[2];
    mslot ds[2][BS_SLOTS];
    mvb vb[BS_SLOTS];
    struct {
        uint8_t valid;
        uint64_t buf, off, size, type;
    } ib;
} mstate;

static mstate want, got;

static void m_bind_sets(mstate *m, unsigned bp, uint64_t layout, uint32_t first, uint32_t count, const uint64_t *sets, uint32_t ndyn, const uint32_t *dyn)
{
    for (uint32_t j = 0; j < BS_SLOTS; j++)
        if (m->ds[bp][j].valid && m->ds[bp][j].layout != layout && !(j >= first && j < first + count)) m->ds[bp][j].valid = 0;
    for (uint32_t i = 0; i < count && first + i < BS_SLOTS; i++) {
        mslot *s = &m->ds[bp][first + i];
        s->valid = 1, s->layout = layout, s->set = sets[i], s->dyn = i < ndyn ? dyn[i] + 1 : 0;
    }
}

/* ---- the operations, applied to the model and, unless skipped, to the driver's copy */
static uint32_t skipped_total;

static void op_pipe(unsigned bp, uint64_t p)
{
    want.pipe[bp] = p;
    if (!vkb_skip_vkCmdBindPipeline(H, bp, (VkPipeline)p)) got.pipe[bp] = p;
    else skipped_total++;
}

static void op_sets(unsigned bp, uint64_t layout, uint32_t first, uint32_t count, const uint64_t *sets, uint32_t ndyn, const uint32_t *dyn)
{
    m_bind_sets(&want, bp, layout, first, count, sets, ndyn, dyn);
    if (!vkb_skip_vkCmdBindDescriptorSets(H, bp, (VkPipelineLayout)layout, first, count, (const VkDescriptorSet *)sets, ndyn, dyn))
        m_bind_sets(&got, bp, layout, first, count, sets, ndyn, dyn);
    else skipped_total++;
}

static void m_vb(mstate *m, uint32_t first, uint32_t count, const uint64_t *b, const uint64_t *o, const uint64_t *sz, const uint64_t *st)
{
    for (uint32_t i = 0; i < count && first + i < BS_SLOTS; i++) {
        mvb *v = &m->vb[first + i];
        v->valid = 1, v->buf = b[i], v->off = o[i], v->size = sz ? sz[i] : VK_WHOLE_SIZE, v->has_stride = st != NULL, v->stride = st ? st[i] : 0;
    }
}

static void op_vb(uint32_t first, uint32_t count, const uint64_t *b, const uint64_t *o, const uint64_t *sz, const uint64_t *st)
{
    m_vb(&want, first, count, b, o, sz, st);
    int sk = st || sz ? vkb_skip_vkCmdBindVertexBuffers2(H, first, count, (const VkBuffer *)b, o, sz, st)
                      : vkb_skip_vkCmdBindVertexBuffers(H, first, count, (const VkBuffer *)b, o);
    if (!sk) m_vb(&got, first, count, b, o, sz, st);
    else skipped_total++;
}

static void op_ib(uint64_t b, uint64_t o, uint64_t sz, uint64_t t, int v2)
{
    if (!v2) sz = VK_WHOLE_SIZE;
    want.ib.valid = 1, want.ib.buf = b, want.ib.off = o, want.ib.size = sz, want.ib.type = t;
    int sk = v2 ? vkb_skip_vkCmdBindIndexBuffer2(H, (VkBuffer)b, o, sz, (VkIndexType)t) : vkb_skip_vkCmdBindIndexBuffer(H, (VkBuffer)b, o, (VkIndexType)t);
    if (!sk) got.ib = want.ib;
    else skipped_total++;
}

/* what a recorded command makes Vulkan forget (mask: BS_*) */
static void op_forget(uint32_t cmd, int what)
{
    vkb_bs_note_cmd(&cb, cmd);
    for (mstate *m = &want;; m = &got) {
        if (what & BS_PIPE) memset(m->pipe, 0, sizeof(m->pipe));
        if (what & BS_DS) memset(m->ds, 0, sizeof(m->ds));
        if (what & BS_VB) memset(m->vb, 0, sizeof(m->vb));
        if (what & BS_IB) memset(&m->ib, 0, sizeof(m->ib));
        if (m == &got) break;
    }
}

static void op_restart(void)
{
    vkb_bs_reset(&cb);
    memset(&want, 0, sizeof(want));
    memset(&got, 0, sizeof(got));
}

static int same_state(void)
{
    for (int bp = 0; bp < 2; bp++) {
        if (want.pipe[bp] && got.pipe[bp] != want.pipe[bp]) return printf("pipe bp %d\n", bp), 0;
        for (int j = 0; j < BS_SLOTS; j++)
            if (want.ds[bp][j].valid && memcmp(&want.ds[bp][j], &got.ds[bp][j], sizeof(mslot)))
                return printf("sets bp %d slot %d want (%llu %llu %llu) got (%d %llu %llu %llu)\n", bp, j, (unsigned long long)want.ds[bp][j].layout,
                              (unsigned long long)want.ds[bp][j].set, (unsigned long long)want.ds[bp][j].dyn, got.ds[bp][j].valid,
                              (unsigned long long)got.ds[bp][j].layout, (unsigned long long)got.ds[bp][j].set, (unsigned long long)got.ds[bp][j].dyn), 0;
    }
    for (int j = 0; j < BS_SLOTS; j++)
        if (want.vb[j].valid && memcmp(&want.vb[j], &got.vb[j], sizeof(mvb))) return printf("vb %d\n", j), 0;
    if (want.ib.valid && memcmp(&want.ib, &got.ib, sizeof(want.ib))) return printf("ib\n"), 0;
    return 1;
}

/* ---- random programs */
static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n)
{
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return (uint32_t)((rng >> 11) % n);
}

static const struct {
    uint32_t cmd;
    int what;
} FORGET[] = {
    {VKB_CMD_vkCmdExecuteCommands, BS_ALL},   {VKB_CMD_vkCmdBeginRenderPass, BS_ALL}, {VKB_CMD_vkCmdEndRenderPass, BS_ALL},
    {VKB_CMD_vkCmdBeginRenderPass2, BS_ALL},  {VKB_CMD_vkCmdEndRenderPass2, BS_ALL},  {VKB_CMD_vkCmdBeginRendering, BS_ALL},
    {VKB_CMD_vkCmdEndRendering, BS_ALL},      {VKB_CMD_vkCmdNextSubpass, BS_ALL},     {VKB_CMD_vkCmdPushDescriptorSet, BS_DS},
    {VKB_CMD_vkCmdPushDescriptorSet2, BS_DS}, {VKB_CMD_vkbPushDescRaw, BS_DS},        {VKB_CMD_vkCmdBindDescriptorSets2, BS_DS},
};

static void random_run(unsigned long iters, unsigned vbmask)
{
    for (unsigned long it = 0; it < iters; it++) {
        switch (rnd(12)) {
        case 0: case 1: op_pipe(rnd(2), 1 + rnd(3)); break;
        case 2: case 3: case 4: case 5: {
            uint64_t sets[40];
            uint32_t dyn[40];
            uint32_t first = rnd(10) == 0 ? 28 + rnd(6) : rnd(5);
            uint32_t count = rnd(12) == 0 ? 15 + rnd(8) : 1 + rnd(3);
            uint32_t ndyn = rnd(3) ? 0 : rnd(count + 1);
            if (ndyn > 40) ndyn = 40;
            for (uint32_t i = 0; i < count && i < 40; i++) sets[i] = 1 + rnd(3);
            for (uint32_t i = 0; i < ndyn; i++) dyn[i] = rnd(3) * 256;
            if (count > 40) count = 40;
            op_sets(rnd(3) == 0 ? 1 : 0, 1 + rnd(2), first, count, sets, ndyn, dyn);
            break;
        }
        case 6: case 7: {
            uint64_t b[4], o[4], sz[4], st[4];
            uint32_t first = rnd(10) == 0 ? 30 + rnd(4) : rnd(4), count = 1 + rnd(3);
            for (int i = 0; i < 4; i++) b[i] = 1 + rnd(2), o[i] = rnd(2) * 64, sz[i] = rnd(2) ? VK_WHOLE_SIZE : 128, st[i] = 4 * (1 + rnd(2));
            uint32_t kind = rnd(3);
            if (vbmask) op_vb(first, count, b, o, kind == 1 ? sz : NULL, kind == 2 ? st : NULL);
            else {
                /* the divisor device: the model still sees the binds; the driver's copy takes all of them (never skipped) */
                m_vb(&want, first, count, b, o, kind == 1 ? sz : NULL, kind == 2 ? st : NULL);
                if (kind) vkb_skip_vkCmdBindVertexBuffers2(H, first, count, (const VkBuffer *)b, o, kind == 1 ? sz : NULL, kind == 2 ? st : NULL);
                else vkb_skip_vkCmdBindVertexBuffers(H, first, count, (const VkBuffer *)b, o);
                m_vb(&got, first, count, b, o, kind == 1 ? sz : NULL, kind == 2 ? st : NULL);
            }
            break;
        }
        case 8: op_ib(1 + rnd(2), rnd(2) * 16, rnd(2) ? VK_WHOLE_SIZE : 64, rnd(2), rnd(2)); break;
        case 9: {
            unsigned k = rnd(sizeof(FORGET) / sizeof(FORGET[0]));
            op_forget(FORGET[k].cmd, FORGET[k].what);
            break;
        }
        case 10:
            if (rnd(8) == 0) {
                /* a new recording: begin, or a reset */
                if (rnd(2)) vkb_bs_begin(&cb), cb.recording = 1;
                op_restart();
            }
            break;
        default: {
            /* repeat the last kind exactly: skips must happen for these */
            op_pipe(0, want.pipe[0] ? want.pipe[0] : 1);
            break;
        }
        }
        if (!same_state()) {
            printf("FAIL random: state differs after iteration %lu (seed state %llx)\n", it, (unsigned long long)rng);
            failures++;
            checks++;
            return;
        }
    }
    checks++;
}

static void directed(void)
{
    uint64_t s1[2] = {10, 11}, s2[2] = {12, 13};
    uint32_t d0[2] = {0, 256}, d1[2] = {256, 0};
    uint64_t b[2] = {5, 6}, o[2] = {0, 64};

    /* pipelines */
    world_init(0);
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "first pipeline bind is sent");
    check(vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "same pipeline again is skipped");
    check(!vkb_skip_vkCmdBindPipeline(H, 1, (VkPipeline)1), "same handle on the other bind point is sent");
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)2), "another pipeline is sent");
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "A B A: the third is sent");
    check(!vkb_skip_vkCmdBindPipeline(H, 1000165000, (VkPipeline)1), "ray tracing bind point never skipped");
    check(!vkb_skip_vkCmdBindPipeline(H, 1000165000, (VkPipeline)1), "ray tracing bind point never skipped (again)");
    static const uint32_t all_cmds[] = {VKB_CMD_vkCmdExecuteCommands, VKB_CMD_vkCmdBeginRenderPass, VKB_CMD_vkCmdEndRenderPass, VKB_CMD_vkCmdBeginRendering,
                                        VKB_CMD_vkCmdEndRendering, VKB_CMD_vkCmdBeginRenderPass2, VKB_CMD_vkCmdEndRenderPass2, VKB_CMD_vkCmdNextSubpass,
                                        VKB_CMD_vkCmdEndRendering2KHR};
    for (unsigned i = 0; i < sizeof(all_cmds) / sizeof(all_cmds[0]); i++) {
        vkb_bs_note_cmd(&cb, all_cmds[i]);
        char what[120];
        snprintf(what, sizeof(what), "pipeline forgotten at %s", vkb_cmd_names[all_cmds[i]]);
        check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1) && vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), what);
        vkb_bs_note_cmd(&cb, all_cmds[i]);
        check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 2, d0) &&
                  vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 2, d0),
              "sets forgotten and then kept");
    }
    cb.recording = 0;
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "not recording: never skipped");
    cb.recording = 1;

    /* a new recording forgets */
    world_init(0);
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    vkb_skip_vkCmdBindIndexBuffer(H, (VkBuffer)3, 0, VK_INDEX_TYPE_UINT16);
    vkb_skip_vkCmdBindVertexBuffers(H, 0, 2, (const VkBuffer *)b, o);
    vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL);
    begin();
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "begin forgets the pipeline");
    check(!vkb_skip_vkCmdBindIndexBuffer(H, (VkBuffer)3, 0, VK_INDEX_TYPE_UINT16), "begin forgets the index buffer");
    check(!vkb_skip_vkCmdBindVertexBuffers(H, 0, 2, (const VkBuffer *)b, o), "begin forgets the vertex buffers");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL), "begin forgets the sets");
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    vkb_bs_reset(&cb);
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "reset / end forgets the pipeline");

    /* descriptor sets */
    world_init(0);
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 2, d0), "first sets bind sent");
    check(vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 2, d0), "exact repeat skipped");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 2, d1), "other dynamic offsets sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 2, d0), "offsets back again: sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s2, 2, d0), "other sets sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL), "no offsets, same sets: sent");
    check(vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL), "... and then skipped");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 1, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL), "other bind point: sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 1, 1, (const VkDescriptorSet *)&s2[1], 0, NULL), "a part with other sets: sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL), "the whole after a part changed: sent");
    check(vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL), "then skipped");
    /* layout disturbance: set 1 was defined with layout 1; a bind of set 0 with layout 2 disturbs it */
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)2, 0, 1, (const VkDescriptorSet *)s2, 0, NULL), "set 0 with another layout: sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL), "the old pair again (set 1 was disturbed): sent");
    check(vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)s1, 0, NULL), "... and again: skipped");
    /* the same layout leaves the other slots alone: bind set 1 alone with layout 1 (other set), then set 0 alone with layout 1 */
    world_init(0);
    vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 1, (const VkDescriptorSet *)&s1[0], 0, NULL);
    vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 1, 1, (const VkDescriptorSet *)&s1[1], 0, NULL);
    check(vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 1, (const VkDescriptorSet *)&s1[0], 0, NULL), "same layout: set 0 kept after set 1 bound");
    check(vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 1, 1, (const VkDescriptorSet *)&s1[1], 0, NULL), "same layout: set 1 kept");
    vkb_bs_note_cmd(&cb, VKB_CMD_vkCmdPushDescriptorSet);
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 1, (const VkDescriptorSet *)&s1[0], 0, NULL), "push descriptors forget the sets");
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    vkb_bs_note_cmd(&cb, VKB_CMD_vkbPushDescRaw);
    check(vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "push descriptors keep the pipeline");
    /* too big to keep */
    world_init(0);
    uint64_t big[20];
    for (int i = 0; i < 20; i++) big[i] = 100 + i;
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 20, (const VkDescriptorSet *)big, 0, NULL), "17+ sets: sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 20, (const VkDescriptorSet *)big, 0, NULL), "17+ sets: never skipped");
    uint32_t dd[20] = {0};
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)big, 20, dd), "17+ dynamic offsets: sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 2, (const VkDescriptorSet *)big, 20, dd), "17+ dynamic offsets: never skipped");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 31, 2, (const VkDescriptorSet *)big, 0, NULL), "past slot 31: sent");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 31, 2, (const VkDescriptorSet *)big, 0, NULL), "past slot 31: never skipped");
    check(!vkb_skip_vkCmdBindDescriptorSets(H, 0, (VkPipelineLayout)1, 0, 0, (const VkDescriptorSet *)big, 0, NULL), "no sets: sent");

    /* vertex and index buffers */
    world_init(0);
    uint64_t sz[2] = {32, 32}, st[2] = {16, 16};
    check(!vkb_skip_vkCmdBindVertexBuffers(H, 0, 2, (const VkBuffer *)b, o), "first vb bind sent");
    check(vkb_skip_vkCmdBindVertexBuffers(H, 0, 2, (const VkBuffer *)b, o), "vb repeat skipped");
    check(vkb_skip_vkCmdBindVertexBuffers2(H, 0, 2, (const VkBuffer *)b, o, NULL, NULL), "v2 without sizes/strides equals v1");
    check(!vkb_skip_vkCmdBindVertexBuffers(H, 1, 2, (const VkBuffer *)b, o), "other first binding sent");
    check(!vkb_skip_vkCmdBindVertexBuffers2(H, 0, 2, (const VkBuffer *)b, o, sz, NULL), "with sizes: sent");
    check(vkb_skip_vkCmdBindVertexBuffers2(H, 0, 2, (const VkBuffer *)b, o, sz, NULL), "... then skipped");
    check(!vkb_skip_vkCmdBindVertexBuffers2(H, 0, 2, (const VkBuffer *)b, o, sz, st), "strides added: sent");
    check(vkb_skip_vkCmdBindVertexBuffers2(H, 0, 2, (const VkBuffer *)b, o, sz, st), "... then skipped");
    check(!vkb_skip_vkCmdBindVertexBuffers(H, 0, 2, (const VkBuffer *)b, o), "v1 after strides: sent");
    uint64_t st2[2] = {16, 20};
    vkb_skip_vkCmdBindVertexBuffers2(H, 0, 2, (const VkBuffer *)b, o, sz, st);
    check(!vkb_skip_vkCmdBindVertexBuffers2(H, 0, 2, (const VkBuffer *)b, o, sz, st2), "one stride changed: sent");
    check(!vkb_skip_vkCmdBindIndexBuffer(H, (VkBuffer)3, 0, VK_INDEX_TYPE_UINT16), "first index bind sent");
    check(vkb_skip_vkCmdBindIndexBuffer(H, (VkBuffer)3, 0, VK_INDEX_TYPE_UINT16), "index repeat skipped");
    check(vkb_skip_vkCmdBindIndexBuffer2(H, (VkBuffer)3, 0, VK_WHOLE_SIZE, VK_INDEX_TYPE_UINT16), "index2 whole size equals index");
    check(!vkb_skip_vkCmdBindIndexBuffer(H, (VkBuffer)3, 0, VK_INDEX_TYPE_UINT32), "other type sent");
    check(!vkb_skip_vkCmdBindIndexBuffer(H, (VkBuffer)3, 16, VK_INDEX_TYPE_UINT32), "other offset sent");
    check(!vkb_skip_vkCmdBindIndexBuffer(H, (VkBuffer)4, 16, VK_INDEX_TYPE_UINT32), "other buffer sent");
    check(!vkb_skip_vkCmdBindIndexBuffer2(H, (VkBuffer)4, 16, 8, VK_INDEX_TYPE_UINT32), "other size sent");
    vkb_bs_note_cmd(&cb, VKB_CMD_vkCmdExecuteCommands);
    check(!vkb_skip_vkCmdBindIndexBuffer2(H, (VkBuffer)4, 16, 8, VK_INDEX_TYPE_UINT32), "execute forgets the index buffer");
    check(!vkb_skip_vkCmdBindVertexBuffers(H, 31, 2, (const VkBuffer *)b, o), "vb past 31: sent");
    check(!vkb_skip_vkCmdBindVertexBuffers(H, 31, 2, (const VkBuffer *)b, o), "vb past 31: never skipped");

    /* switches */
    world_init(VKB_EMU_DIVISOR);
    vkb_skip_vkCmdBindVertexBuffers(H, 0, 2, (const VkBuffer *)b, o);
    check(!vkb_skip_vkCmdBindVertexBuffers(H, 0, 2, (const VkBuffer *)b, o), "divisor emulation: vertex buffers never skipped");
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    check(vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "divisor emulation: pipelines still skipped");
    knob_on = 0;
    world_init(0);
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1) && !cb.bs, "server says off: nothing skipped, nothing allocated");
    knob_on = 1, knob_veto = 1;
    world_init(0);
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1) && !cb.bs, "server veto (asynchronous compile): nothing skipped");
    knob_veto = 0, knob_known = 0;
    world_init(0);
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1) && !vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "server's switches not in yet: nothing skipped");
    knob_known = 1;
    setenv("VKBRIDGE_SKIP_REDUNDANT_BINDS", "0", 1);
    sw_env = -2;
    knob_on = 1;
    world_init(0);
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "guest env 0 beats the server's on");
    setenv("VKBRIDGE_SKIP_REDUNDANT_BINDS", "1", 1);
    sw_env = -2;
    knob_on = 0;
    world_init(0);
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    check(vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "guest env 1 beats the server's off");
    knob_veto = 1;
    world_init(0);
    vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1);
    check(!vkb_skip_vkCmdBindPipeline(H, 0, (VkPipeline)1), "guest env 1 does not beat the veto");
    knob_veto = 0, knob_on = 1;
    unsetenv("VKBRIDGE_SKIP_REDUNDANT_BINDS");
    sw_env = -2;
}

int main(int argc, char **argv)
{
    if (argc > 1) rng ^= strtoull(argv[1], NULL, 0) * 0x2545f4914f6cdd1dull;
    unsigned long iters = argc > 2 ? strtoul(argv[2], NULL, 0) : 200000;
    directed();
    for (int run = 0; run < 8; run++) {
        world_init(run & 1 ? VKB_EMU_DIVISOR : 0);
        memset(&want, 0, sizeof(want));
        memset(&got, 0, sizeof(got));
        uint32_t s0 = skipped_total;
        random_run(iters, !(run & 1));
        char what[80];
        snprintf(what, sizeof(what), "random run %d did skip some binds (%u)", run, skipped_total - s0);
        check(skipped_total > s0 || (run & 1) == 1, what);
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
