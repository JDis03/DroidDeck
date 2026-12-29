/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * DRAWSIG: what each submitted command buffer was made of, one line per submit, to tell a frame
 * the program recorded differently from one it recorded the same. RE Village's title (G925, 2026-11-19): the distant mountain is
 * missing in ~30 % of frames with no GPU fault, and no switch of ours or of vkd3d-proton moved it; whether the game records a
 * different frame then (a CPU-side skip), or the same frame whose GPU-chosen draw count drops, or the same frame drawn and lost,
 * is the next question. With VKBRIDGE_DRAWSIG=1 (<cache dir>/env, presets, the server's environment; read at device creation)
 * the command stream's replay (server_conn.c vkb_sv_vkEndCommandBuffer) sums, per command buffer, the commands that reached
 * the driver:
 *   d   direct draws (vkCmdDraw, DrawIndexed, DrawMulti*)       i   indirect calls / the sum of their drawCount
 *   ic  indirect-count calls / the sum of their maxDrawCount    rp  render passes (BeginRenderPass*, BeginRendering)
 *   cs  dispatches  ci indirect dispatches  q vkCmdBeginQuery  cq vkCmdCopyQueryPoolResults  ec vkCmdExecuteCommands
 *   cr  vkCmdBeginConditionalRenderingEXT  L draws/dispatches left out (no pipeline bound, server_conn.c)
 * and three 64-bit FNV-1a signatures over the draw, dispatch, bind and pass commands in order:
 *   A   command id + the pipeline bound at it + a direct command's own arguments (no handles: a still scene gives one value)
 *   a   command id + pipeline only (A without the arguments: per-frame constants in direct draws can't split it)
 *   B   the commands' raw bytes after the command buffer handle (indirect buffers and offsets included: moves every frame)
 * Each vkQueueSubmit/vkQueueSubmit2 then writes to vkbridge-drawsig.log (the session folder; else the cache dir):
 *   D <device> <pid> <comm> <CLOCK_MONOTONIC ns>                 once per device, at its first submit
 *   S <CLOCK_MONOTONIC ns> <device> <queue> <n> [r<recording> A= a= B= d= i= ic= rp= cs= ci= q= cq= ec= cr= L=]...
 *   E <device> lines <n>                                          when its window closes
 * ([?] for a command buffer recorded without the counter). The window is VKBRIDGE_DRAWSIG_S seconds from the device's first
 * submit (default 240) and at most 400000 lines a device. The clock is the latency log's (VKBRIDGE_LATLOG), so each submit can
 * be put on the present that follows it. Off (the default): the replay reads one flag per command buffer and one per command,
 * the submit path one per call; nothing else. Diagnostic only.
 * Tier 2 (VKBRIDGE_DRAWSIG=2; with VKBRIDGE_DRAWSIG_PROC=<name> only that process's devices): RE Village's title frame is GPU-driven
 * (470 indirect-count calls a frame, the same every frame while the mountain is missing in ~1/3 of them), so the counts the GPU
 * chose are the next thing to see. After each render pass end that is not a suspension (vkCmdEndRenderPass(2), vkCmdEndRendering
 * of a rendering not begun SUSPENDING: nothing may be recorded between a suspended part and its resume), the command buffer gets,
 * for the pass's indirect-count calls: a fill of a control word, a barrier (indirect reads and transfers -> transfers), copies of
 * each call's count word and first 20 bytes of arguments, and of the control word, into a server-owned host-coherent ring (8 MB a
 * device, its own memory: the CPU never reads the game's), then the batch's tag and a barrier (transfers -> everything and the host,
 * so the game's next write to its count buffers waits for our read). A reader thread (every 0.5 s, no driver calls) prints, once a
 * batch's tag has landed,
 *   V <device> r<recording> <CLOCK_MONOTONIC ns> p<pass> n=<calls> ctl=<ok|BAD got/want> ai=<sum of first instanceCounts> c=<counts>
 * and 'VL <device> <n> lost' for batches whose tag never came (3 s). The control word is the positive check: a value the GPU fills
 * and copies the same way as a count, so 'counts constant' can't come from a read that sees nothing. Tier 2 CHANGES the GPU's
 * work (two barriers and small copies after each such pass); within the S-line window only.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DS_SLOTS 8192 /* command buffers remembered (open addressing, last recording wins) */
#define DS_LINES_MAX 400000u
#define DS_CBS_LINE 64

typedef struct ds_slot {
    VkCommandBuffer cb;
    uint64_t rec;
    vkb_ds_acc a;
} ds_slot;

typedef struct ds_dev {
    uint32_t id;
    uint64_t first_ns;
    uint32_t lines;
    uint8_t ended;
} ds_dev;

static uint8_t ds_on[VKB_MAX_TABLES], ds_t2[VKB_MAX_TABLES], ds_closed[VKB_MAX_TABLES];
static __thread VkBuffer t2_cbuf[1024], t2_abuf[1024];
static __thread VkDeviceSize t2_coff[1024], t2_aoff[1024];
static __thread uint32_t t2_n, t2_trunc;
#define RING_SLOTS (1u << 18) /* 32 B each: 8 MB */
typedef struct ds_ring {
    uint32_t table;
    VkBuffer buf;
    VkDeviceMemory mem;
    volatile uint32_t *map;
    uint32_t next;
    int failed;
} ds_ring;
static ds_ring ds_rings[16];
typedef struct ds_batch {
    uint32_t table, slot, n, pass, ctl;
    uint64_t rec, ns;
} ds_batch;
#define BATCHES 65536
static ds_batch ds_pend[BATCHES];
static uint32_t ds_pend_head, ds_pend_tail; /* under ds_lock */
static int ds_reader_up;
static int ds_file(void); /* lock held */
static uint32_t ds_secs = 240;
static pthread_mutex_t ds_lock = PTHREAD_MUTEX_INITIALIZER;
static ds_slot ds_tab[DS_SLOTS];
static uint64_t ds_recs;
static ds_dev ds_devs[64];
static int ds_fd = -1, ds_said_fail;
static char ds_line[DS_CBS_LINE * 200 + 256];

static uint64_t ds_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void vkb_drawsig_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    const char *v = vkb_srv_env("VKBRIDGE_DRAWSIG");
    ds_on[t->id] = v && *v && strcmp(v, "0");
    if (!ds_on[t->id]) return;
    const char *s = vkb_srv_env("VKBRIDGE_DRAWSIG_S");
    if (s && atoi(s) > 0) ds_secs = (uint32_t)atoi(s);
    const char *pn = vkb_srv_env("VKBRIDGE_DRAWSIG_PROC");
    ds_t2[t->id] = !strcmp(v, "2") && (!pn || !*pn || (t->proc && !strcmp(t->proc->comm, pn)));
    ds_closed[t->id] = 0;
    if (ds_t2[t->id]) VKB_INFO("drawsig: device %u: tier 2: count values copied after each pass into the server's ring (VKBRIDGE_DRAWSIG=2)", t->id);
    VKB_INFO("drawsig: device %u: a line per submit with each command buffer's draw counts and shape in vkbridge-drawsig.log, "
             "for %u s from its first submit (VKBRIDGE_DRAWSIG)", t->id, ds_secs);
}

int vkb_drawsig_on(const vkb_srv_table *t) { return t && t->id < VKB_MAX_TABLES && ds_on[t->id]; }

static inline uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static inline uint32_t rd32(const uint8_t *p, uint32_t n, uint32_t at)
{
    uint32_t v = 0;
    if (at + 4 <= n) memcpy(&v, p + at, 4);
    return v;
}

void vkb_drawsig_begin(const vkb_srv_table *t, vkb_ds_acc *a)
{
    memset(a, 0, sizeof(*a));
    a->on = 1;
    a->t2 = t && t->id < VKB_MAX_TABLES && ds_t2[t->id] && !__atomic_load_n(&ds_closed[t->id], __ATOMIC_RELAXED);
    pthread_mutex_lock(&ds_lock);
    a->rec = ++ds_recs;
    pthread_mutex_unlock(&ds_lock);
    t2_n = t2_trunc = 0;
    a->sa = a->sa0 = a->sb = 0xcbf29ce484222325ull;
}

/* one command that reached the driver; p/n its stream entry (the command buffer handle first, 8 bytes), gfx/comp the pipelines
 * bound after it ran */
/* the device's ring, made on first use on the recording thread (driver calls on a request thread only); NULL if it can't be */
static ds_ring *ring_get(vkb_srv_table *t)
{
    ds_ring *r = NULL, *fr = NULL;
    pthread_mutex_lock(&ds_lock);
    for (int i = 0; i < 16; i++) {
        if (ds_rings[i].buf && ds_rings[i].table == t->id) { r = &ds_rings[i]; break; }
        if (!ds_rings[i].buf && !ds_rings[i].failed && !fr) fr = &ds_rings[i];
    }
    if (!r && fr) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (VkDeviceSize)RING_SLOTS * 32,
                                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
        VkBuffer b = VK_NULL_HANDLE;
        VkDeviceMemory m = VK_NULL_HANDLE;
        void *map = NULL;
        VkMemoryRequirements mr;
        VkPhysicalDeviceMemoryProperties mp;
        uint32_t type = UINT32_MAX;
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (t->real.vkCreateBuffer(t->device, &bci, NULL, &b) == VK_SUCCESS) {
            t->real.vkGetBufferMemoryRequirements(t->device, b, &mr);
            t->real.vkGetPhysicalDeviceMemoryProperties(t->physical, &mp);
            for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
                if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) type = i;
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, type};
            if (type != UINT32_MAX && t->real.vkAllocateMemory(t->device, &ai, NULL, &m) == VK_SUCCESS &&
                t->real.vkBindBufferMemory(t->device, b, m, 0) == VK_SUCCESS &&
                t->real.vkMapMemory(t->device, m, 0, VK_WHOLE_SIZE, 0, &map) == VK_SUCCESS && map) {
                memset(map, 0, (size_t)RING_SLOTS * 32);
                fr->table = t->id, fr->buf = b, fr->mem = m, fr->map = map, fr->next = 0;
                r = fr;
                VKB_INFO("drawsig: device %u: tier 2 ring of %u slots in memory type %u", t->id, RING_SLOTS, type);
            }
        }
        if (!r) {
            if (m) t->real.vkFreeMemory(t->device, m, NULL);
            if (b) t->real.vkDestroyBuffer(t->device, b, NULL);
            fr->failed = 1, fr->table = t->id;
            VKB_WARN("drawsig: device %u: tier 2 ring could not be made (memory type %u); no count values", t->id, type);
        }
    }
    pthread_mutex_unlock(&ds_lock);
    return r;
}

/* lock held: batches whose tag has landed get their V line (in order of recording); one not landed after 3 s, or at its device's
 * end (final: the device has been waited idle, so it never will), is counted lost. No driver calls: the ring is host-coherent, ours. */
static void ds_drain(uint64_t now, uint32_t final_table)
{
    static char line[1024 * 12 + 256];
    uint32_t lost[16] = {0};
    for (uint32_t k = ds_pend_tail; k != ds_pend_head; k++) {
        ds_batch *b = &ds_pend[k % BATCHES];
        if (b->table == UINT32_MAX) continue; /* done */
        ds_ring *r = NULL;
        for (int i = 0; i < 16; i++)
            if (ds_rings[i].buf && ds_rings[i].table == b->table) r = &ds_rings[i];
        if (!r) { b->table = UINT32_MAX; continue; }
        volatile uint32_t *h = r->map + (size_t)b->slot * 8;
        if (h[0] != (uint32_t)b->rec) {
            if (b->table == final_table || now - b->ns >= 3000000000ull) lost[r - ds_rings]++, b->table = UINT32_MAX;
            continue;
        }
        uint32_t got = h[3];
        size_t n = (size_t)snprintf(line, sizeof(line), "V %u r%llu %llu p%u n=%u ctl=%s", b->table, (unsigned long long)b->rec,
                                    (unsigned long long)b->ns, b->pass, b->n, got == b->ctl ? "ok" : "BAD");
        if (got != b->ctl) n += (size_t)snprintf(line + n, sizeof(line) - n, " %u/%u", got, b->ctl);
        uint64_t ai = 0;
        for (uint32_t i = 0; i < b->n; i++) ai += r->map[((size_t)b->slot + 1 + i) * 8 + 2]; /* indexCount|vertexCount, instanceCount */
        n += (size_t)snprintf(line + n, sizeof(line) - n, " ai=%llu c=", (unsigned long long)ai);
        for (uint32_t i = 0; i < b->n && n + 16 < sizeof(line); i++)
            n += (size_t)snprintf(line + n, sizeof(line) - n, i ? ",%u" : "%u", r->map[((size_t)b->slot + 1 + i) * 8]);
        line[n++] = '\n';
        int fd = ds_file();
        if (fd >= 0 && write(fd, line, n) < 0) { }
        b->table = UINT32_MAX;
    }
    while (ds_pend_tail != ds_pend_head && ds_pend[ds_pend_tail % BATCHES].table == UINT32_MAX) ds_pend_tail++;
    for (int i = 0; i < 16; i++)
        if (lost[i] && ds_file() >= 0) {
            int n = snprintf(line, sizeof(line), "VL %u %u lost\n", ds_rings[i].table, lost[i]);
            if (write(ds_fd, line, (size_t)n) < 0) { }
        }
}

static void *ds_reader(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts = {0, 500000000};
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&ds_lock);
        ds_drain(ds_now(), UINT32_MAX);
        pthread_mutex_unlock(&ds_lock);
    }
    return NULL;
}

/* after a pass that is not suspended: snapshot this pass's indirect-count calls (see the head comment) */
static void t2_inject(vkb_srv_table *t, VkCommandBuffer cb, vkb_ds_acc *a)
{
    uint32_t n = t2_n;
    t2_n = 0;
    if (!n) return;
    ds_ring *r = ring_get(t);
    if (!r) return;
    uint32_t need = n + 1, base = __atomic_fetch_add(&r->next, need, __ATOMIC_RELAXED) % RING_SLOTS;
    if (base + need > RING_SLOTS) base = 0; /* the ring's start (an old batch there has long been read) */
    VkDeviceSize H = (VkDeviceSize)base * 32;
    uint32_t ctl = (uint32_t)(a->rec * 2654435761u) ^ (a->rp << 20) ^ 0x5a000000u;
    vkb_dispatch *dt = &t->dt;
    dt->vkCmdFillBuffer(cb, r->buf, H + 16, 4, ctl);
    dt->vkCmdFillBuffer(cb, r->buf, H + 4, 4, a->rp);
    dt->vkCmdFillBuffer(cb, r->buf, H + 8, 4, n);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
    dt->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb,
                             0, NULL, 0, NULL);
    /* one vkCmdCopyBuffer per source buffer, all its regions at once */
    static __thread VkBufferCopy reg[2048];
    static __thread uint8_t done_c[1024], done_a[1024];
    memset(done_c, 0, n), memset(done_a, 0, n);
    for (uint32_t i = 0; i < n; i++) {
        for (int pass = 0; pass < 2; pass++) {
            VkBuffer src = pass ? t2_abuf[i] : t2_cbuf[i];
            if (pass ? done_a[i] : done_c[i]) continue;
            uint32_t m = 0;
            for (uint32_t j = i; j < n; j++) {
                if (!done_c[j] && t2_cbuf[j] == src) reg[m++] = (VkBufferCopy){t2_coff[j], H + 32 * (1 + (VkDeviceSize)j), 4}, done_c[j] = 1;
                if (!done_a[j] && t2_abuf[j] == src) reg[m++] = (VkBufferCopy){t2_aoff[j], H + 32 * (1 + (VkDeviceSize)j) + 4, 20}, done_a[j] = 1;
            }
            if (m) dt->vkCmdCopyBuffer(cb, src, r->buf, m, reg);
        }
    }
    VkBufferCopy cc = {H + 16, H + 12, 4}; /* the control word, the same way as a count */
    dt->vkCmdCopyBuffer(cb, r->buf, r->buf, 1, &cc);
    VkMemoryBarrier mb2 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
    dt->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb2, 0, NULL, 0, NULL);
    dt->vkCmdFillBuffer(cb, r->buf, H, 4, (uint32_t)a->rec); /* the tag: last */
    VkMemoryBarrier mb3 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
    dt->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb3, 0,
                             NULL, 0, NULL);
    pthread_mutex_lock(&ds_lock);
    if (ds_pend_head - ds_pend_tail < BATCHES)
        ds_pend[ds_pend_head++ % BATCHES] = (ds_batch){t->id, base, n, a->rp, ctl, a->rec, ds_now()};
    if (!ds_reader_up) {
        pthread_t th;
        if (pthread_create(&th, NULL, ds_reader, NULL) == 0) pthread_detach(th), ds_reader_up = 1;
    }
    pthread_mutex_unlock(&ds_lock);
}

void vkb_drawsig_device_destroy(vkb_srv_table *t)
{
    if (!t) return;
    pthread_mutex_lock(&ds_lock);
    ds_drain(ds_now(), t->id); /* the device was waited idle: everything of it has landed (or never will) */
    for (int i = 0; i < 16; i++)
        if (ds_rings[i].table == t->id && (ds_rings[i].buf || ds_rings[i].failed)) {
            if (ds_rings[i].buf) {
                t->real.vkUnmapMemory(t->device, ds_rings[i].mem);
                t->real.vkDestroyBuffer(t->device, ds_rings[i].buf, NULL);
                t->real.vkFreeMemory(t->device, ds_rings[i].mem, NULL);
            }
            memset(&ds_rings[i], 0, sizeof(ds_rings[i]));
        }
    for (uint32_t k = ds_pend_tail; k != ds_pend_head; k++)
        if (ds_pend[k % BATCHES].table == t->id) ds_pend[k % BATCHES].table = UINT32_MAX; /* its ring is gone: never read */
    if (t->id < VKB_MAX_TABLES) ds_t2[t->id] = ds_on[t->id] = 0;
    pthread_mutex_unlock(&ds_lock);
}

void vkb_drawsig_cmd(vkb_srv_table *t, VkCommandBuffer cb, vkb_ds_acc *a, uint32_t id, const uint8_t *p, uint32_t n, uint64_t gfx, uint64_t comp,
                     vkb_arena *arena)
{
    if (a->t2) {
        if (id == VKB_CMD_vkCmdDrawIndirectCount || id == VKB_CMD_vkCmdDrawIndexedIndirectCount) {
            if (t2_n < 1024 && n >= 44) {
                memcpy(&t2_abuf[t2_n], p + 8, 8), memcpy(&t2_aoff[t2_n], p + 16, 8);
                memcpy(&t2_cbuf[t2_n], p + 24, 8), memcpy(&t2_coff[t2_n], p + 32, 8);
                /* names the client made ahead (server_bufmap.c): the copies below go to the driver */
                t2_abuf[t2_n] = vkb_bufmap_fix_table(t, t2_abuf[t2_n]);
                t2_cbuf[t2_n] = vkb_bufmap_fix_table(t, t2_cbuf[t2_n]);
                t2_n++;
            } else
                t2_trunc++;
        } else if (id == VKB_CMD_vkCmdBeginRendering) {
            vkb_dec d;
            vkb_dec_init(&d, p, n, arena, NULL, 0);
            (void)vkb_dec_u64(&d);
            VkRenderingInfo ri;
            memset(&ri, 0, sizeof(ri));
            if (vkb_dec_u8(&d) && vkb_dec_u32(&d) == 1) vkb_dec_VkRenderingInfo(&d, &ri);
            a->susp = !d.err && (ri.flags & VK_RENDERING_SUSPENDING_BIT); /* unreadable: treated as not suspending is unsafe -> */
            if (d.err) a->susp = 1;                                       /* a rendering we can't read is never followed by copies */
        } else if ((id == VKB_CMD_vkCmdEndRendering && !a->susp) || id == VKB_CMD_vkCmdEndRenderPass || id == VKB_CMD_vkCmdEndRenderPass2)
            t2_inject(t, cb, a);
        else if (id == VKB_CMD_vkCmdEndRendering)
            a->susp = 0; /* the next part (resuming) decides again; this part's calls stay pending */
    }

    int kind = 0; /* 1 draw (graphics pipeline), 2 dispatch (compute), 3 bind, 4 pass begin */
    int direct = 0;
    switch (id) {
    case VKB_CMD_vkCmdDraw:
    case VKB_CMD_vkCmdDrawIndexed:
    case VKB_CMD_vkCmdDrawMultiEXT:
    case VKB_CMD_vkCmdDrawMultiIndexedEXT: a->d++, kind = 1, direct = 1; break;
    case VKB_CMD_vkCmdDrawIndirect:
    case VKB_CMD_vkCmdDrawIndexedIndirect: a->i_calls++, a->i_sum += rd32(p, n, 24), kind = 1; break; /* cb buf off drawCount stride */
    case VKB_CMD_vkCmdDrawIndirectCount:
    case VKB_CMD_vkCmdDrawIndexedIndirectCount: a->ic_calls++, a->ic_max += rd32(p, n, 40), kind = 1; break; /* cb buf off cbuf coff max */
    case VKB_CMD_vkCmdDrawIndirectByteCountEXT: a->i_calls++, kind = 1; break;
    case VKB_CMD_vkCmdDispatch:
    case VKB_CMD_vkCmdDispatchBase: a->cs++, kind = 2, direct = 1; break;
    case VKB_CMD_vkCmdDispatchIndirect: a->ci++, kind = 2; break;
    case VKB_CMD_vkCmdBindPipeline: a->binds++, kind = 3, direct = 1; break; /* its bind point + pipeline handle (stable) */
    case VKB_CMD_vkCmdBeginRenderPass:
    case VKB_CMD_vkCmdBeginRenderPass2:
    case VKB_CMD_vkCmdBeginRendering: a->rp++, kind = 4; break;
    case VKB_CMD_vkCmdBeginQuery: a->q++; return;
    case VKB_CMD_vkCmdCopyQueryPoolResults: a->cq++; return;
    case VKB_CMD_vkCmdExecuteCommands: a->ec++; return;
    case VKB_CMD_vkCmdBeginConditionalRenderingEXT: a->cr++; return;
    default: return;
    }
    uint64_t pipe = kind == 2 ? comp : kind == 1 ? gfx : 0;
    a->sa = fnv(a->sa, &id, 4), a->sa0 = fnv(a->sa0, &id, 4);
    a->sa = fnv(a->sa, &pipe, 8), a->sa0 = fnv(a->sa0, &pipe, 8);
    if (direct && n > 8) a->sa = fnv(a->sa, p + 8, n - 8);
    a->sb = fnv(a->sb, &id, 4);
    if (kind != 4 && n > 8) a->sb = fnv(a->sb, p + 8, n - 8); /* a pass's info names views/framebuffers: not in B either */
}

void vkb_drawsig_recorded(const vkb_srv_table *t, VkCommandBuffer cb, const vkb_ds_acc *a)
{
    (void)t;
    if (!cb) return;
    uint64_t h = (uint64_t)(uintptr_t)cb * 0x9E3779B97F4A7C15ull;
    pthread_mutex_lock(&ds_lock);
    uint64_t rec = a->rec;
    uint32_t i = (uint32_t)(h >> 51), k = 0;
    for (; k < DS_SLOTS; i = (i + 1) & (DS_SLOTS - 1), k++)
        if (ds_tab[i].cb == cb || !ds_tab[i].cb) break;
    if (k == DS_SLOTS) i = (uint32_t)(h >> 51); /* full: the home slot is overwritten (its command buffer prints [?] later) */
    ds_tab[i].cb = cb, ds_tab[i].rec = rec, ds_tab[i].a = *a;
    pthread_mutex_unlock(&ds_lock);
}

/* lock held */
static const ds_slot *ds_find(VkCommandBuffer cb)
{
    uint64_t h = (uint64_t)(uintptr_t)cb * 0x9E3779B97F4A7C15ull;
    for (uint32_t i = (uint32_t)(h >> 51), k = 0; k < DS_SLOTS; i = (i + 1) & (DS_SLOTS - 1), k++) {
        if (ds_tab[i].cb == cb) return &ds_tab[i];
        if (!ds_tab[i].cb) return NULL;
    }
    return NULL;
}

/* lock held */
static int ds_file(void)
{
    if (ds_fd >= 0) return ds_fd;
    char dir[600], path[700];
    if (vkb_report_dir(dir, sizeof(dir))) snprintf(path, sizeof(path), "%s/vkbridge-drawsig.log", dir);
    else if (vkb_pcache_dir() && *vkb_pcache_dir()) snprintf(path, sizeof(path), "%s/vkbridge-drawsig.log", vkb_pcache_dir());
    else snprintf(path, sizeof(path), "vkbridge-drawsig.log");
    ds_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (ds_fd < 0) {
        if (!ds_said_fail++) VKB_WARN("drawsig: cannot open %s; no lines", path);
        return -1;
    }
    static const char head[] = "# vkbridge drawsig 1: D dev pid comm ns | S ns dev queue n [r A a B d i ic rp cs ci q cq ec cr L]... | E dev lines n;"
                               " CLOCK_MONOTONIC ns (format: see server_drawsig.c)\n";
    if (write(ds_fd, head, sizeof(head) - 1) < 0) { /* a full disk: the lines fail too */ }
    VKB_INFO("drawsig: lines in %s", path);
    return ds_fd;
}

/* lock held: the device's window, NULL once closed (the E line is written then) */
static ds_dev *ds_window(vkb_srv_table *t, uint64_t now, int fd)
{
    ds_dev *d = NULL;
    for (unsigned i = 0; i < sizeof(ds_devs) / sizeof(ds_devs[0]); i++) {
        if (ds_devs[i].first_ns && ds_devs[i].id == t->id) { d = &ds_devs[i]; break; }
        if (!ds_devs[i].first_ns && !d) d = &ds_devs[i];
    }
    if (!d) return NULL;
    if (!d->first_ns || d->id != t->id) {
        memset(d, 0, sizeof(*d));
        d->id = t->id, d->first_ns = now;
        const vkb_srv_proc *p = t->proc;
        int k = snprintf(ds_line, sizeof(ds_line), "D %u %d %s %llu\n", t->id, p ? p->pid : 0, p && *p->comm ? p->comm : "?",
                         (unsigned long long)now);
        if (write(fd, ds_line, (size_t)k) < 0) { }
    }
    if (d->ended) return NULL;
    if (now - d->first_ns > (uint64_t)ds_secs * 1000000000ull || d->lines >= DS_LINES_MAX) {
        d->ended = 1;
        if (t->id < VKB_MAX_TABLES) __atomic_store_n(&ds_closed[t->id], 1, __ATOMIC_RELAXED); /* tier 2 copies stop too */
        int k = snprintf(ds_line, sizeof(ds_line), "E %u lines %u\n", t->id, d->lines);
        if (write(fd, ds_line, (size_t)k) < 0) { }
        VKB_INFO("drawsig: device %u: window closed after %u lines", t->id, d->lines);
        return NULL;
    }
    return d;
}

void vkb_drawsig_submit(vkb_srv_table *t, VkQueue q, uint32_t n, const VkCommandBuffer *cbs)
{
    if (!vkb_drawsig_on(t)) return;
    uint64_t now = ds_now();
    pthread_mutex_lock(&ds_lock);
    int fd = ds_file();
    ds_dev *d = fd >= 0 ? ds_window(t, now, fd) : NULL;
    if (!d) {
        pthread_mutex_unlock(&ds_lock);
        return;
    }
    size_t cap = sizeof(ds_line), k = 0;
    k += (size_t)snprintf(ds_line + k, cap - k, "S %llu %u %llx %u", (unsigned long long)now, t->id,
                          (unsigned long long)(uintptr_t)q & 0xffffffull, n);
    for (uint32_t i = 0; i < n && i < DS_CBS_LINE && k + 220 < cap; i++) {
        const ds_slot *s = ds_find(cbs[i]);
        if (!s) {
            k += (size_t)snprintf(ds_line + k, cap - k, " [?]");
            continue;
        }
        const vkb_ds_acc *a = &s->a;
        k += (size_t)snprintf(ds_line + k, cap - k,
                              " [r%llu A=%016llx a=%016llx B=%016llx d=%u i=%u/%llu ic=%u/%llu rp=%u cs=%u ci=%u q=%u cq=%u ec=%u cr=%u L=%u]",
                              (unsigned long long)s->rec, (unsigned long long)a->sa, (unsigned long long)a->sa0, (unsigned long long)a->sb, a->d,
                              a->i_calls, (unsigned long long)a->i_sum, a->ic_calls, (unsigned long long)a->ic_max, a->rp, a->cs, a->ci, a->q,
                              a->cq, a->ec, a->cr, a->left);
    }
    if (n > DS_CBS_LINE) k += (size_t)snprintf(ds_line + k, cap - k, " [+%u more]", n - DS_CBS_LINE);
    ds_line[k++] = '\n';
    if (write(fd, ds_line, k) < 0) { }
    d->lines++;
    pthread_mutex_unlock(&ds_lock);
}
