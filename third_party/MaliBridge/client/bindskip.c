/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * VKBRIDGE_SKIP_REDUNDANT_BINDS=1: a bind that repeats what the command buffer already has bound is not encoded
 * (fewer bytes on the socket, fewer calls for the server to replay and for every hook on the way to the driver).
 * The idea is DXVK-Sarek's "skip redundant binds"; this is the bridge's own, on the client, before encoding.
 *
 * What is tracked, per command buffer (struct vkb_bs, allocated when the switch is first on):
 *   pipelines   the last vkCmdBindPipeline per bind point (graphics, compute)
 *   sets        per bind point and set number: the record (pipeline layout handle, first set, count, set handles, dynamic
 *               offsets) of the vkCmdBindDescriptorSets call that defines the slot. A call is redundant only when it is an
 *               exact repeat of ONE record that still defines every slot it covers. Any other call replaces the slots it
 *               covers and forgets the slots (same bind point) that a record with a different layout handle defines:
 *               Vulkan keeps sets across a bind with another layout only where the layouts are compatible, and only the
 *               identical handle is taken as that.
 *   vertex      per binding: buffer, offset, size, and the stride when vkCmdBindVertexBuffers2 gave one
 *   index       buffer, offset, size, type
 * Forgotten (so the next bind is sent) at: vkBeginCommandBuffer, vkResetCommandBuffer, vkResetCommandPool and the end of
 * a recording; vkCmdExecuteCommands, render pass and rendering begin/end and next subpass (everything: after a secondary
 * the primary's state is undefined, and the server records commands of its own around passes); push descriptors, the raw
 * template push and vkCmdBindDescriptorSets2 (sets: the push-descriptor emulation binds sets of its own); shader objects.
 *
 * What does not skip: other bind points, calls with more than 16 sets or 16 dynamic offsets or a binding past 31 (they
 * clear what they cover), a command buffer that is not recording (the usual warning follows).
 *
 * The switch is the guest's VKBRIDGE_SKIP_REDUNDANT_BINDS (0 forces off) else the server's (game preset, <cache dir>/env,
 * VKB_KNOB_SKIP_BINDS_SHIFT); default off. The server vetoes it while an asynchronous compile that drops draws is on
 * (server_async.c modes 1 and 2: draws stay dropped until the next graphics bind, so a repeat bind of a stand-in that has become
 * ready matters), and the vertex-buffer part is off on a device with the divisor emulation (it changes the real binding
 * of a slot at a draw and puts it back at a later one, relying on the binds in between).
 *
 * Elden Ring piece 6 (11-21, ported from mod/skip-redundant-binds 6d147c8d onto the t84 line; knob bits 26/28 here):
 * VKBRIDGE_SKIP_REDUNDANT_BINDS=count tracks and counts exactly as =1 would skip, and skips nothing (Step 0: how many of a game's
 * binds repeat). With =1 or =count, a line every 10 s: 'binds over 10.0 s (N frames): pipeline S of T repeated, ...; ~X of Y binds a
 * frame (skipped | would skip)'; at exit with VKBRIDGE_STATS the run's totals as before.
 */
#define _GNU_SOURCE
#include "vkb_client.h"
#include "gen/vkb_client_gen.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BS_SLOTS 32
#define BS_RECS (BS_SLOTS + 1)
#define BS_SETS 16
#define BS_DYN 16

enum { BS_PIPE = 1, BS_DS = 2, BS_VB = 4, BS_IB = 8, BS_ALL = 15 };
enum { K_PIPE, K_DS, K_VB, K_IB, K_N };

typedef struct {
    VkPipelineLayout layout;
    uint32_t first, count, ndyn;
    VkDescriptorSet sets[BS_SETS];
    uint32_t dyn[BS_DYN];
} bs_rec;

typedef struct {
    int8_t rec[BS_SLOTS]; /* index into recs, -1: not known */
    bs_rec recs[BS_RECS];
} bs_ds;

typedef struct {
    uint8_t valid, has_stride;
    VkBuffer buf;
    VkDeviceSize off, size, stride;
} bs_vb;

struct vkb_bs {
    int on[K_N];         /* this recording */
    VkPipeline pipe[2];  /* VK_NULL_HANDLE: not known */
    bs_ds ds[2];
    bs_vb vb[BS_SLOTS];
    struct {
        uint8_t valid;
        VkBuffer buf;
        VkDeviceSize off, size;
        VkIndexType type;
    } ib;
};

/* totals of the run, for VKBRIDGE_STATS; the window's, for the 10 s line */
static uint64_t st_seen[K_N], st_skipped[K_N], st_bytes;
static uint64_t win_seen[K_N], win_skipped[K_N], win_start_ns, win_frames0, win_calls;
static int count_only; /* VKBRIDGE_SKIP_REDUNDANT_BINDS=count */
static int vb_off_said; /* skipping on, vertex buffers not (divisor emulation) */

static uint64_t bs_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void win_line_at(int final)
{
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    if (pthread_mutex_trylock(&lk)) return;
    uint64_t now = bs_now_ns(), start = __atomic_load_n(&win_start_ns, __ATOMIC_RELAXED);
    if (!start && !final) {
        __atomic_store_n(&win_start_ns, now, __ATOMIC_RELAXED);
        win_frames0 = vkb_frames_presented();
    } else if (start && (final || now - start >= 10000000000ull)) {
        static const char *const nm[K_N] = {"pipeline", "descriptor sets", "vertex buffers", "index buffer"};
        uint64_t fr = vkb_frames_presented() - win_frames0, ts = 0, tn = 0;
        char line[512];
        int o = snprintf(line, sizeof(line), "binds over %.1f s (%llu frames):", (now - start) / 1e9, (unsigned long long)fr);
        for (int k = 0; k < K_N; k++) {
            uint64_t a = __atomic_exchange_n(&win_skipped[k], 0, __ATOMIC_RELAXED), b = __atomic_exchange_n(&win_seen[k], 0, __ATOMIC_RELAXED);
            ts += a, tn += b;
            o += snprintf(line + o, sizeof(line) - (size_t)o, "%s %s %llu of %llu repeated", k ? "," : "", nm[k], (unsigned long long)a,
                          (unsigned long long)b);
        }
        snprintf(line + o, sizeof(line) - (size_t)o, "; ~%llu of %llu binds a frame %s (VKBRIDGE_SKIP_REDUNDANT_BINDS=%s)%s%s",
                 (unsigned long long)(fr ? ts / fr : ts), (unsigned long long)(fr ? tn / fr : tn), count_only ? "would skip" : "skipped",
                 count_only ? "count" : "1", vb_off_said && !count_only ? "; vertex buffers not tracked (divisor emulation)" : "",
                 final ? " (at exit)" : "");
        vkb_log_info_always("%s", line);
        __atomic_store_n(&win_start_ns, now, __ATOMIC_RELAXED);
        win_frames0 = vkb_frames_presented();
    }
    pthread_mutex_unlock(&lk);
}

static void win_line(void) { win_line_at(0); }
static void win_final(void) { win_line_at(1); }

static void stat(int k, int skipped, size_t bytes)
{
    __atomic_add_fetch(&st_seen[k], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&win_seen[k], 1, __ATOMIC_RELAXED);
    if (skipped) {
        __atomic_add_fetch(&st_skipped[k], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&win_skipped[k], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&st_bytes, bytes, __ATOMIC_RELAXED);
    }
    if ((__atomic_add_fetch(&win_calls, 1, __ATOMIC_RELAXED) & 4095) == 1) win_line();
}

void vkb_bs_stats_log(void)
{
    static const char *const nm[K_N] = {"pipeline", "descriptor set", "vertex buffer", "index buffer"};
    uint64_t any = 0;
    for (int k = 0; k < K_N; k++) any += st_seen[k];
    if (!any) return;
    vkb_log(VKB_LOG_ERROR, "  skipped repeated binds (VKBRIDGE_SKIP_REDUNDANT_BINDS), about %llu KB not encoded:", (unsigned long long)(st_bytes >> 10));
    for (int k = 0; k < K_N; k++)
        vkb_log(VKB_LOG_ERROR, "    %-16s %9llu of %9llu", nm[k], (unsigned long long)st_skipped[k], (unsigned long long)st_seen[k]);
}

/* ------------------------------------------------------------------ the switch */

static int sw_env = -2; /* the guest's VKBRIDGE_SKIP_REDUNDANT_BINDS: 1, 0, -1 not set (-2: not read yet) */

static int bs_switch(vkb_cmdbuf *cb, int *vb_ok)
{
    if (sw_env == -2) {
        const char *v = getenv("VKBRIDGE_SKIP_REDUNDANT_BINDS");
        sw_env = v && *v ? (!strcmp(v, "count") ? 2 : strcmp(v, "0") != 0) : -1;
        if (sw_env == 2) count_only = 1;
        if (sw_env >= 1) atexit(win_final); /* the last window's line, however short */
        if (sw_env >= 1)
            vkb_log_info_always("bind skip: VKBRIDGE_SKIP_REDUNDANT_BINDS=%s (%s)", sw_env == 2 ? "count" : v,
                     sw_env == 2 ? "repeated binds counted, nothing skipped" : "repeated binds not encoded");
    }
    int env = sw_env;
    int known;
    *vb_ok = !(cb->device && cb->device->pd && (cb->device->pd->caps.emu & VKB_EMU_DIVISOR));
    if (env == 2) { /* counting changes nothing sent: no veto, every kind counted */
        *vb_ok = 1;
        return 1;
    }
    if (vkb_client_knob(VKB_KNOB_SKIP_BINDS_VETO_SHIFT, &known) == 1 || !known) return 0;
    int on = env >= 0 ? env : vkb_client_knob(VKB_KNOB_SKIP_BINDS_SHIFT, &known) == 1;
    if (on && !*vb_ok) vb_off_said = 1;
    return on;
}

static void ds_clear(bs_ds *d)
{
    memset(d->rec, -1, sizeof(d->rec));
}

void vkb_bs_reset(vkb_cmdbuf *cb)
{
    struct vkb_bs *s = cb->bs;
    if (!s) return;
    memset(s->pipe, 0, sizeof(s->pipe));
    ds_clear(&s->ds[0]);
    ds_clear(&s->ds[1]);
    memset(s->vb, 0, sizeof(s->vb));
    memset(&s->ib, 0, sizeof(s->ib));
}

void vkb_bs_begin(vkb_cmdbuf *cb)
{
    int vb_ok = 1;
    int on = bs_switch(cb, &vb_ok);
    if (!on && !cb->bs) return;
    if (!cb->bs) {
        cb->bs = calloc(1, sizeof(*cb->bs));
        if (!cb->bs) return;
    }
    cb->bs->on[K_PIPE] = cb->bs->on[K_DS] = cb->bs->on[K_IB] = on;
    cb->bs->on[K_VB] = on && vb_ok;
    vkb_bs_reset(cb);
}

void vkb_bs_free(vkb_cmdbuf *cb)
{
    free(cb->bs);
    cb->bs = NULL;
}

/* ------------------------------------------------------------------ what each recorded command forgets */

static uint8_t cls[VKB_CMD_COUNT];
static int cls_ready;

static void cls_init(void)
{
    static const struct {
        const char *part;
        int prefix;
        uint8_t what;
    } rules[] = {
        {"vkCmdExecuteCommands", 1, BS_ALL},   {"vkCmdBeginRenderPass", 1, BS_ALL}, {"vkCmdEndRenderPass", 1, BS_ALL},
        {"vkCmdNextSubpass", 1, BS_ALL},       {"vkCmdBeginRendering", 1, BS_ALL},  {"vkCmdEndRendering", 1, BS_ALL},
        {"vkCmdBindShadersEXT", 1, BS_ALL},    {"vkCmdExecuteGenerated", 1, BS_ALL}, {"vkCmdPreprocessGenerated", 1, BS_ALL},
        {"PushDescriptor", 0, BS_DS},          {"PushDescRaw", 0, BS_DS},           {"vkCmdBindDescriptorSets2", 1, BS_DS},
        {"DescriptorBuffer", 0, BS_DS},        {"vkCmdSetDescriptorBufferOffsets", 1, BS_DS},
    };
    for (uint32_t i = 0; i < VKB_CMD_COUNT; i++) {
        const char *n = vkb_cmd_names[i];
        uint8_t w = 0;
        for (unsigned r = 0; n && r < sizeof(rules) / sizeof(rules[0]); r++)
            if (rules[r].prefix ? !strncmp(n, rules[r].part, strlen(rules[r].part)) : strstr(n, rules[r].part) != NULL) w |= rules[r].what;
        cls[i] = w;
    }
    __atomic_store_n(&cls_ready, 1, __ATOMIC_RELEASE);
}

void vkb_bs_note_cmd(vkb_cmdbuf *cb, uint32_t cmd)
{
    if (!__atomic_load_n(&cls_ready, __ATOMIC_ACQUIRE)) cls_init();
    uint8_t w = cmd < VKB_CMD_COUNT ? cls[cmd] : 0;
    if (!w) return;
    struct vkb_bs *s = cb->bs;
    if (w & BS_PIPE) memset(s->pipe, 0, sizeof(s->pipe));
    if (w & BS_DS) ds_clear(&s->ds[0]), ds_clear(&s->ds[1]);
    if (w & BS_VB) memset(s->vb, 0, sizeof(s->vb));
    if (w & BS_IB) memset(&s->ib, 0, sizeof(s->ib));
}

/* ------------------------------------------------------------------ binds */

static struct vkb_bs *active(VkCommandBuffer h, int kind)
{
    vkb_cmdbuf *cb = vkb_cb(h);
    if (!cb || !cb->recording || !cb->bs || !cb->bs->on[kind]) return NULL;
    return cb->bs;
}

/* the size of the encoded entry a skipped command would have been: header 8, payload (as the wire stub writes it), padded to 8 */
static size_t entry_size(size_t payload)
{
    return (8 + payload + 7) & ~(size_t)7;
}

int vkb_skip_vkCmdBindPipeline(VkCommandBuffer h, VkPipelineBindPoint bp, VkPipeline p)
{
    struct vkb_bs *s = active(h, K_PIPE);
    if (!s || (uint32_t)bp > 1) return 0;
    int same = p != VK_NULL_HANDLE && s->pipe[bp] == p;
    stat(K_PIPE, same, entry_size(8 + 4 + 8));
    s->pipe[bp] = p;
    return same && !count_only;
}

/* slot bookkeeping for one bind point: put `rec` (or -1) on slots first..first+count-1; forget the others defined with another layout */
static void ds_apply(bs_ds *d, VkPipelineLayout layout, uint32_t first, uint32_t count, const bs_rec *rec)
{
    for (uint32_t i = first; i < first + count; i++) d->rec[i] = -1;
    for (uint32_t j = 0; j < BS_SLOTS; j++)
        if (d->rec[j] >= 0 && d->recs[d->rec[j]].layout != layout) d->rec[j] = -1;
    if (!rec) return;
    uint8_t used[BS_RECS] = {0};
    for (uint32_t j = 0; j < BS_SLOTS; j++)
        if (d->rec[j] >= 0) used[d->rec[j]] = 1;
    int f = 0;
    while (f < BS_RECS && used[f]) f++;
    if (f == BS_RECS) return; /* cannot happen: 32 slots reference at most 32 of 33 */
    d->recs[f] = *rec;
    for (uint32_t i = first; i < first + count; i++) d->rec[i] = (int8_t)f;
}

int vkb_skip_vkCmdBindDescriptorSets(VkCommandBuffer h, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t count,
                                     const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
    struct vkb_bs *s = active(h, K_DS);
    if (!s || (uint32_t)bp > 1 || !count || !sets) return 0;
    bs_ds *d = &s->ds[bp];
    if (first >= BS_SLOTS || count > BS_SLOTS - first || count > BS_SETS || ndyn > BS_DYN || (ndyn && !dyn)) {
        /* too big to keep: forget what it covers (and what its layout disturbs), send it */
        uint32_t n = first >= BS_SLOTS ? 0 : (count > BS_SLOTS - first ? BS_SLOTS - first : count);
        ds_apply(d, layout, first < BS_SLOTS ? first : 0, n, NULL);
        stat(K_DS, 0, 0);
        return 0;
    }
    int r = d->rec[first];
    if (r >= 0) {
        const bs_rec *x = &d->recs[r];
        int same = x->layout == layout && x->first == first && x->count == count && x->ndyn == ndyn &&
                   !memcmp(x->sets, sets, count * sizeof(*sets)) && (!ndyn || !memcmp(x->dyn, dyn, ndyn * sizeof(*dyn)));
        for (uint32_t i = 0; same && i < count; i++) same = d->rec[first + i] == r;
        if (same) {
            stat(K_DS, 1, entry_size(8 + 4 + 8 + 4 + 4 + 1 + 4 + count * 8 + 4 + (ndyn ? 1 + 4 + ndyn * 4 : 1)));
            return !count_only;
        }
    }
    bs_rec rec;
    memset(&rec, 0, sizeof(rec));
    rec.layout = layout, rec.first = first, rec.count = count, rec.ndyn = ndyn;
    memcpy(rec.sets, sets, count * sizeof(*sets));
    if (ndyn) memcpy(rec.dyn, dyn, ndyn * sizeof(*dyn));
    ds_apply(d, layout, first, count, &rec);
    stat(K_DS, 0, 0);
    return 0;
}

static int vb_bind(VkCommandBuffer h, uint32_t first, uint32_t count, const VkBuffer *b, const VkDeviceSize *o, const VkDeviceSize *sz,
                   const VkDeviceSize *st)
{
    struct vkb_bs *s = active(h, K_VB);
    if (!s || !count || !b || !o) return 0;
    if (first >= BS_SLOTS || count > BS_SLOTS - first) {
        for (uint64_t i = first; i < BS_SLOTS && i < (uint64_t)first + count; i++) s->vb[i].valid = 0;
        stat(K_VB, 0, 0);
        return 0;
    }
    int same = 1;
    for (uint32_t i = 0; same && i < count; i++) {
        const bs_vb *v = &s->vb[first + i];
        same = v->valid && v->buf == b[i] && v->off == o[i] && v->size == (sz ? sz[i] : VK_WHOLE_SIZE) && v->has_stride == (st != NULL) &&
               (!st || v->stride == st[i]);
    }
    if (same) {
        stat(K_VB, 1, entry_size(8 + 4 + 4 + (1 + 4 + count * 8) * 2 + (sz ? 1 + 4 + count * 8 : 1) + (st ? 1 + 4 + count * 8 : 1)));
        return !count_only;
    }
    for (uint32_t i = 0; i < count; i++) {
        bs_vb *v = &s->vb[first + i];
        v->valid = 1, v->buf = b[i], v->off = o[i], v->size = sz ? sz[i] : VK_WHOLE_SIZE;
        v->has_stride = st != NULL, v->stride = st ? st[i] : 0;
    }
    stat(K_VB, 0, 0);
    return 0;
}

int vkb_skip_vkCmdBindVertexBuffers(VkCommandBuffer h, uint32_t first, uint32_t count, const VkBuffer *b, const VkDeviceSize *o)
{
    return vb_bind(h, first, count, b, o, NULL, NULL);
}

int vkb_skip_vkCmdBindVertexBuffers2(VkCommandBuffer h, uint32_t first, uint32_t count, const VkBuffer *b, const VkDeviceSize *o,
                                     const VkDeviceSize *sz, const VkDeviceSize *st)
{
    return vb_bind(h, first, count, b, o, sz, st);
}

static int ib_bind(VkCommandBuffer h, VkBuffer b, VkDeviceSize o, VkDeviceSize sz, VkIndexType t)
{
    struct vkb_bs *s = active(h, K_IB);
    if (!s) return 0;
    int same = s->ib.valid && s->ib.buf == b && s->ib.off == o && s->ib.size == sz && s->ib.type == t;
    stat(K_IB, same, entry_size(8 + 8 + 8 + 4));
    s->ib.valid = 1, s->ib.buf = b, s->ib.off = o, s->ib.size = sz, s->ib.type = t;
    return same && !count_only;
}

int vkb_skip_vkCmdBindIndexBuffer(VkCommandBuffer h, VkBuffer b, VkDeviceSize o, VkIndexType t)
{
    return ib_bind(h, b, o, VK_WHOLE_SIZE, t);
}

int vkb_skip_vkCmdBindIndexBuffer2(VkCommandBuffer h, VkBuffer b, VkDeviceSize o, VkDeviceSize sz, VkIndexType t)
{
    return ib_bind(h, b, o, sz, t);
}
