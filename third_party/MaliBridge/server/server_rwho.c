/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * RWHO: for a GPU READ fault the driver logs, which pipelines ran and which pushed values equal the faulting address.
 * DIAGNOSTIC, off by default: VKBRIDGE_RWHO=1 (read at vkCreateDevice, so a game's preset may set it).
 *
 * Why: the READ fault family on Arm Mali r49p1 (Mali-G925 RE8 gameplay, RE4, Elden Ring; Mali-G720 MC7 Tokyo Xtreme Racer): the
 * driver logs 'sideband(<VA>), status(...2c1)' (exception 0xc1 TRANSLATION_FAULT, bits 8-9 = 2: a read) where <VA> reads as a
 * float value (0x3dccccc0 ~ 0.1f, 0x3f800000 = 1.0f) or a fill pattern, not an address. HYPOTHESIS: a shader loads a 64-bit
 * device address from the wrong or a reused slot and reads through it. vkd3d-proton on Mali passes every root CBV/SRV/UAV as a
 * raw device address at the START of the push constant block (state.c d3d12_root_signature_init_push_constants, uploaded with
 * vkCmdPushConstants at offset 0; root constants and table offsets follow), and with maxPushConstantsSize 256 no root signature
 * needs its push UBO there. So the pushes the driver got are where such a value would sit.
 *
 * Installed at the bottom of the device's dispatch (beneath every layer, the bridge's own re-pushes after its BC dispatches
 * included: what the driver got): vkBeginCommandBuffer, vkCmdBindPipeline, vkCmdPushConstants(2) go to one server-wide ring of
 * events (VKBRIDGE_RWHO_RING, default 16384; lock-free: an atomic index and a sequence per slot); vkCreateBuffer,
 * vkGetBufferDeviceAddress and vkDestroyBuffer fill a table of buffers by handle (size, usage, address, destroyed when).
 * The record (server_lostlog.c calls vkb_rwho_explain on a thread of its own, after reading the app's timelines): per command
 * buffer of the submissions in flight, its events since its last begin, the pipelines bound (with their stage hashes), every
 * push whose 32- or 64-bit value at a 4-byte position equals the VA ('exact'), lies on its 64-byte line ('line') or lies up to
 * 4 KiB below it ('base+off': the VA = the value + a field offset); the same test over the whole ring (the base rate: a value
 * pushed everywhere names nothing); the buffer whose address range holds the VA. Evidence for a reader, not a verdict.
 * Off: nothing is installed and nothing is allocated. On: the ring (16384 x 176 bytes = 2.75 MiB), the buffer table (65536 x 40
 * bytes = 2.5 MiB) and the device slots (64 x 72 bytes = 4.5 KiB): about 5.3 MiB, once, server-wide.
 *
 * Which devices (re8 R1 on the G925 tablet: Steam, steamwebhelper, gldriverquery, mangoapp and explorer.exe made 50 devices
 * before re8.exe's; 16 slots, never freed, and a spare path that served a device past them only when its driver calls equalled
 * device 0's; they did not, so the game's device got no hooks and the 11 READ lines no record): each hooked device has a slot of
 * its own with its own saved driver calls (a slot is 72 bytes, so 64 of them); a slot is freed at vkDestroyDevice (the short-lived
 * probe devices give theirs back); VKBRIDGE_RWHO_PROC=<process name>[,<name>...] (as the server names the process: re8.exe)
 * hooks only those processes' devices, so other programs neither take slots nor fill the ring with their events. Unset: every
 * device, as before. All 64 slots live at once: the device is not recorded and a line says to set VKBRIDGE_RWHO_PROC. No
 * eviction of a live device: its hooks cannot be taken back (t->dt and the layers above copied them at its creation), and a
 * hooked device without a slot would call another device's saved driver calls.
 *
 * Command buffers recorded long ago (re8 RW2 on the G925 tablet, RE8's freeze spot: in all 64 READ records one of the same two
 * command buffers was in flight, '0 event(s) since its begin (its begin is older than the ring)' even with a 262144-event ring:
 * recorded once and submitted again and again, so the ring held nothing of it): a record per command buffer, beside the ring,
 * of its LAST recording (VKBRIDGE_RWHO_CBS slots, default 4096; about 408 bytes each = ~1.6 MiB; 4 tried per handle, else the
 * one used longest ago is reused; freed at vkFreeCommandBuffers / vkDestroyCommandPool): when and by whom it was made, its pool
 * (the client's own fence/timeline mirror command buffers, client/syncmirror.c, come over the wire like the app's: named by their
 * shape), its usage flags, fills and copies, the stream summary,
 * made, its last begin (the app's own recording = the replay of the app's stream at its vkEndCommandBuffer; else the bridge's,
 * named by the app's request it ran inside or its own thread's name); its submissions since that begin (more than one: submitted
 * again without re-recording) and in all; the pipelines bound (6), descriptor sets bound (4), secondary command buffers run (4),
 * its pushes (count, bytes, a hash), the pushed 64-bit values that look like device addresses (8; at an 8-byte offset, high word
 * 1..0xffff, 4-aligned; named by the buffer that holds them) and two 256-bit filters of every pushed 32/64-bit value's 64-byte line and 4 KiB page (the VA tested against
 * them: 'no pushed value on its line' is certain, 'may' is a filter's yes). Printed for every command buffer in flight at a
 * READ record.
 * Pipelines (RW2: 116 binds 'not in the pipeline table': server_lostlog.c's table is 4096 slots, one per handle, and RE8 makes
 * more pipelines): rwho's own table, filled beneath every layer at vkCreateGraphicsPipelines/vkCreateComputePipelines
 * (VKBRIDGE_RWHO_PIPES slots, default 16384, 72 bytes each = 1.1 MiB, 4 tried per handle; freed at vkDestroyPipeline): who made
 * it (the app's vkCreate*Pipelines request, the bridge inside another request, or a bridge thread by its name) and, from the
 * compile guard's table entry (vkb_ll_pipeline), its stage hashes; 'no stage hashes' = it did not go through the guard.
 */
#define _GNU_SOURCE
#include "vkb_lostlog.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <time.h>

#include "vkb_gen.h"

#define RW_DATA 128     /* push bytes an event holds (a longer push: several events) */
#define RW_BUF_SLOTS 65536
#define RW_DEVS 64 /* live hooked devices at once (72 bytes each) */
#define RW_MATCH_CB 6   /* match lines a command buffer */
#define RW_MATCH_REC 16 /* ... a record */
#define RW_PIPES 8      /* pipelines named a command buffer */

enum { EV_BEGIN = 1, EV_BIND, EV_PUSH };

typedef struct rw_ev {
    uint64_t seq; /* 0 while written; else its index + 1 */
    uint64_t cb, t_ns, obj; /* obj: the pipeline (bind) or the layout (push) */
    uint8_t kind, bp;
    uint16_t off, n;
    uint32_t stages;
    uint8_t data[RW_DATA];
} rw_ev;

typedef struct rw_buf {
    uint64_t h; /* 0 while written */
    uint64_t size, addr, dead_ns;
    uint64_t nm; /* the name the client gave it (server_bufmap.c), 0: none (the driver's handle is what the app has) */
    uint32_t usage;
} rw_buf;

typedef struct rw_dev {
    VkDevice dev;
    const vkb_srv_table *t; /* NULL: a free slot (published last, read first) */
    PFN_vkBeginCommandBuffer begin;
    PFN_vkCmdBindPipeline bind;
    PFN_vkCmdPushConstants push;
    PFN_vkCmdPushConstants2 push2;
    PFN_vkCreateBuffer create_buf;
    PFN_vkGetBufferDeviceAddress bda;
    PFN_vkDestroyBuffer destroy_buf;
    PFN_vkAllocateCommandBuffers alloc_cb;
    PFN_vkFreeCommandBuffers free_cb;
    PFN_vkCreateCommandPool create_pool;
    PFN_vkDestroyCommandPool destroy_pool;
    PFN_vkCmdBindDescriptorSets bind_sets;
    PFN_vkCmdExecuteCommands exec;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkCreateGraphicsPipelines create_gfx;
    PFN_vkCreateComputePipelines create_comp;
    PFN_vkDestroyPipeline destroy_pipe;
    PFN_vkCmdFillBuffer fill;
    PFN_vkCmdCopyBuffer copy;
} rw_dev;

#define RW_PROBE 4 /* slots tried per handle in the command buffer and pipeline tables */
#define RW_CB_PIPES 6
#define RW_CB_VALS 8
#define RW_CB_SETS 4
#define RW_CB_EXECS 4
#define RW_POOLS 1024

/* A command buffer's last recording (see the header). cb: 0 free, 1 being filled. */
typedef struct rw_cbr {
    uint64_t cb;
    uint64_t pool, alloc_ns, begin_ns, sub_ns;
    uint32_t begins, subs, subs_all, binds, dsb, pushes, push_bytes, push_hash, nval_all, nexec_all;
    uint32_t bflags, fills, copies; /* its last begin's usage flags; buffer fills and copies in it */
    uint16_t alloc_cmd, begin_cmd, pool_cmd; /* the running wire request + 1 (0: a thread of the bridge's own) */
    uint8_t dslot, begin_app, pool_seen, npipe, nval, nset, nexec;
    uint8_t pbp[RW_CB_PIPES];
    char alloc_thr[16], begin_thr[16], pool_thr[16];
    uint64_t pipes[RW_CB_PIPES];
    uint64_t vals[RW_CB_VALS];
    uint16_t valat[RW_CB_VALS];
    uint64_t sets[RW_CB_SETS];
    uint64_t execs[RW_CB_EXECS];
    uint64_t bl_line[4], bl_page[4];
} rw_cbr;

typedef struct rw_pool {
    uint64_t pool;
    uint16_t cmd;
    char thr[16];
} rw_pool;

/* A pipeline as made beneath every layer. p: 0 free, 1 being filled. */
typedef struct rw_pp {
    uint64_t p;
    uint64_t h[3];
    uint32_t stg[3];
    uint16_t cmd, req_cmd; /* the running request + 1 where the driver made it / where the compile guard was asked for it */
    uint8_t nh, kind, req_seen; /* kind 0 graphics, 1 compute */
    uint32_t seq;
    char thr[16];
} rw_pp;

int vkb_rwho_on;
static rw_ev *ring;
static uint32_t ring_mask;
static uint64_t head;
static rw_buf *bufs;
static uint64_t span_lo = ~0ull, span_hi, last_bda;
static uint32_t naddr;
static int rw_max = 12;
static pthread_mutex_t dev_lock = PTHREAD_MUTEX_INITIALIZER;
static rw_dev devs[RW_DEVS];
static int ndevs; /* the slots ever used (free ones among them have t NULL) */
static rw_cbr *cbrs;
static uint32_t cbr_n = 4096;
static rw_pool pools[RW_POOLS];
static rw_pp *pps;
static uint32_t pp_n = 16384, pp_seq;

static inline uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline uint32_t slot_of(uint64_t h, uint32_t n)
{
    h ^= h >> 17;
    h *= 0x9e3779b97f4a7c15ull;
    return (uint32_t)(h >> 40) & (n - 1);
}

/* The calling device's saved calls: by the VkDevice, else by the current table, else the first live slot's (a call off a
 * connection thread; the same driver in the process). */
static const rw_dev *dev_for(VkDevice d)
{
    int n = __atomic_load_n(&ndevs, __ATOMIC_ACQUIRE), first = -1;
    const vkb_srv_table *t = d ? NULL : vkb_srv_current_table();
    for (int i = 0; i < n; i++) {
        const vkb_srv_table *st = __atomic_load_n(&devs[i].t, __ATOMIC_ACQUIRE);
        if (!st) continue;
        if (first < 0) first = i;
        if (d ? devs[i].dev == d : st == t) return &devs[i];
    }
    if (d && (t = vkb_srv_current_table()))
        for (int i = 0; i < n; i++)
            if (__atomic_load_n(&devs[i].t, __ATOMIC_ACQUIRE) == t) return &devs[i];
    return &devs[first < 0 ? 0 : first];
}

#define H64(x) ((uint64_t)(uintptr_t)(x))

static void thr_name(char out[16])
{
    memset(out, 0, 16);
    if (prctl(PR_GET_NAME, (unsigned long)out, 0, 0, 0) != 0) out[0] = 0;
    out[15] = 0;
}

static inline uint16_t running(void)
{
    uint32_t r = vkb_srv_running_cmd();
    return r > 0xffff ? 0 : (uint16_t)r;
}

static rw_cbr *cbr_find(uint64_t h)
{
    if (!cbrs || h < 2) return NULL;
    uint32_t s = slot_of(h, cbr_n);
    for (int k = 0; k < RW_PROBE; k++) {
        rw_cbr *r = &cbrs[(s + k) & (cbr_n - 1)];
        if (__atomic_load_n(&r->cb, __ATOMIC_ACQUIRE) == h) return r;
    }
    return NULL;
}

/* A cleared record for h, marked 'being filled' (the caller fills it and stores cb = h): h's own, a free slot of its 4, else the
 * one used longest ago. */
static rw_cbr *cbr_new(uint64_t h)
{
    if (!cbrs || h < 2) return NULL;
    uint32_t s = slot_of(h, cbr_n);
    rw_cbr *best = NULL;
    uint64_t bt = ~0ull;
    for (int k = 0; k < RW_PROBE; k++) {
        rw_cbr *r = &cbrs[(s + k) & (cbr_n - 1)];
        uint64_t c = __atomic_load_n(&r->cb, __ATOMIC_ACQUIRE);
        if (c == h) {
            best = r;
            break;
        }
        if (c == 0) {
            uint64_t z = 0;
            if (__atomic_compare_exchange_n(&r->cb, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                memset((char *)r + sizeof(r->cb), 0, sizeof(*r) - sizeof(r->cb));
                return r;
            }
            continue;
        }
        if (c == 1) continue;
        uint64_t t = r->alloc_ns;
        if (r->begin_ns > t) t = r->begin_ns;
        if (r->sub_ns > t) t = r->sub_ns;
        if (t < bt) bt = t, best = r;
    }
    if (!best) return NULL;
    __atomic_store_n(&best->cb, 1, __ATOMIC_RELEASE);
    memset((char *)best + sizeof(best->cb), 0, sizeof(*best) - sizeof(best->cb));
    return best;
}

static int dev_slot(const rw_dev *d) { return (int)(d - devs); }

/* The device of a command buffer: its record's slot, else as dev_for */
static const rw_dev *dev_for_cb(VkCommandBuffer cb)
{
    const rw_cbr *r = cbr_find(H64(cb));
    if (r) {
        int i = r->dslot;
        if (i < __atomic_load_n(&ndevs, __ATOMIC_ACQUIRE) && __atomic_load_n(&devs[i].t, __ATOMIC_ACQUIRE)) return &devs[i];
    }
    return dev_for(VK_NULL_HANDLE);
}

static rw_pp *pp_find(uint64_t p)
{
    if (!pps || p < 2) return NULL;
    uint32_t s = slot_of(p, pp_n);
    for (int k = 0; k < RW_PROBE; k++) {
        rw_pp *r = &pps[(s + k) & (pp_n - 1)];
        if (__atomic_load_n(&r->p, __ATOMIC_ACQUIRE) == p) return r;
    }
    return NULL;
}

static void pp_put(uint64_t p, int kind, uint16_t cmd, const char *thr)
{
    if (!pps || p < 2) return;
    uint32_t s = slot_of(p, pp_n), bs = ~0u;
    rw_pp *best = NULL;
    for (int k = 0; k < RW_PROBE; k++) {
        rw_pp *r = &pps[(s + k) & (pp_n - 1)];
        uint64_t c = __atomic_load_n(&r->p, __ATOMIC_ACQUIRE);
        if (c == p) {
            best = r;
            break;
        }
        if (c == 0) {
            uint64_t z = 0;
            if (__atomic_compare_exchange_n(&r->p, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                best = r;
                break;
            }
            continue;
        }
        if (c != 1 && r->seq < bs) bs = r->seq, best = r;
    }
    if (!best) return;
    __atomic_store_n(&best->p, 1, __ATOMIC_RELEASE);
    best->nh = 0, best->kind = (uint8_t)kind, best->cmd = cmd, best->req_cmd = 0, best->req_seen = 0;
    best->seq = __atomic_add_fetch(&pp_seq, 1, __ATOMIC_RELAXED);
    memcpy(best->thr, thr, 16);
    __atomic_store_n(&best->p, p, __ATOMIC_RELEASE);
}

/* server_lostlog.c's vkb_ll_pipeline (the compile guard, after the pipeline is made, on the thread that asked for it: the driver
 * may have made it on the guard's compile thread 'vkb-compile'): its stage hashes and the request it was made for */
void vkb_rwho_pipeline(uint64_t p, const uint64_t *h, const uint32_t *stg, uint32_t nh)
{
    rw_pp *r = pp_find(p);
    if (!r) return;
    r->req_cmd = running(), r->req_seen = 1;
    uint8_t n = nh > 3 ? 3 : (uint8_t)nh;
    for (uint8_t i = 0; i < n; i++) r->h[i] = h[i], r->stg[i] = stg ? stg[i] : 0;
    __atomic_store_n(&r->nh, n, __ATOMIC_RELEASE);
}

static inline uint32_t bl_hash(uint64_t x)
{
    x ^= x >> 29;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 32;
    return (uint32_t)x;
}
static inline void bl_add(uint64_t *b, uint64_t x)
{
    uint32_t h = bl_hash(x);
    b[(h & 255) >> 6] |= 1ull << (h & 63);
    b[((h >> 8) & 255) >> 6] |= 1ull << ((h >> 8) & 63);
}
static inline int bl_has(const uint64_t *b, uint64_t x)
{
    uint32_t h = bl_hash(x);
    return (b[(h & 255) >> 6] >> (h & 63) & 1) && (b[((h >> 8) & 255) >> 6] >> ((h >> 8) & 63) & 1);
}
static inline void bl_value(rw_cbr *r, uint64_t v)
{
    if (!v) return;
    bl_add(r->bl_line, v & ~63ull);
    bl_add(r->bl_page, v >> 12);
}

static void cbr_push(VkCommandBuffer cb, uint32_t off, uint32_t size, const void *data)
{
    rw_cbr *r = cbr_find(H64(cb));
    const uint8_t *p = data;
    if (!r || !p) return;
    r->pushes++, r->push_bytes += size;
    uint32_t hsh = r->push_hash ^ off;
    for (uint32_t i = 0; i < size; i++) hsh = (hsh ^ p[i]) * 16777619u;
    r->push_hash = hsh;
    for (uint32_t k = 0; k + 4 <= size; k += 4) {
        uint32_t v32;
        memcpy(&v32, p + k, 4);
        bl_value(r, v32);
        if (k + 8 > size) continue;
        uint64_t v64;
        memcpy(&v64, p + k, 8);
        bl_value(r, v64);
        /* a device address: at an 8-byte push offset (vkd3d-proton's root descriptors), high word 1..0xffff (48-bit), 4-aligned */
        if (((off + k) & 7) || !(v64 >> 32) || (v64 >> 48) || (v64 & 3)) continue;
        r->nval_all++;
        uint8_t q = 0;
        while (q < r->nval && r->vals[q] != v64) q++;
        if (q == r->nval && q < RW_CB_VALS) r->vals[q] = v64, r->valat[q] = (uint16_t)(off + k), r->nval++;
    }
}

static void ev_put(uint8_t kind, VkCommandBuffer cb, uint8_t bp, uint64_t obj, uint32_t stages, uint32_t off, uint32_t n, const void *data)
{
    uint64_t s = __atomic_fetch_add(&head, 1, __ATOMIC_RELAXED);
    rw_ev *e = &ring[s & ring_mask];
    __atomic_store_n(&e->seq, 0, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    e->cb = (uint64_t)(uintptr_t)cb, e->t_ns = now_ns(), e->obj = obj;
    e->kind = kind, e->bp = bp, e->off = (uint16_t)off, e->n = (uint16_t)n, e->stages = stages;
    if (n) memcpy(e->data, data, n);
    __atomic_store_n(&e->seq, s + 1, __ATOMIC_RELEASE);
}

static void push_put(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size, const void *data)
{
    const uint8_t *p = data;
    if (!p) return;
    for (uint32_t done = 0; done < size && off + done < 65536;) {
        uint32_t k = size - done < RW_DATA ? size - done : RW_DATA;
        ev_put(EV_PUSH, cb, 0, (uint64_t)(uintptr_t)l, st, off + done, k, p + done);
        done += k;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL rw_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    ev_put(EV_BEGIN, cb, 0, 0, 0, 0, 0, NULL);
    const rw_dev *d = dev_for_cb(cb);
    uint64_t h = H64(cb);
    rw_cbr *r = cbr_find(h);
    if (!r && (r = cbr_new(h))) { /* not seen made (made beneath rwho, or its record reused): alloc_ns stays 0 */
        r->dslot = (uint8_t)dev_slot(d);
        __atomic_store_n(&r->cb, h, __ATOMIC_RELEASE);
    }
    if (r) {
        r->begins++, r->begin_ns = now_ns(), r->subs = 0;
        r->binds = r->dsb = r->pushes = r->push_bytes = r->nval_all = r->nexec_all = r->fills = r->copies = 0;
        r->bflags = bi ? (uint32_t)bi->flags : 0;
        r->push_hash = 2166136261u;
        r->npipe = r->nval = r->nset = r->nexec = 0;
        memset(r->bl_line, 0, sizeof(r->bl_line));
        memset(r->bl_page, 0, sizeof(r->bl_page));
        r->begin_app = vkb_srv_replay_cb == cb, r->begin_cmd = running();
        thr_name(r->begin_thr);
    }
    return d->begin(cb, bi);
}

static VKAPI_ATTR void VKAPI_CALL rw_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    uint8_t b = (uint8_t)(bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 : 2);
    ev_put(EV_BIND, cb, b, (uint64_t)(uintptr_t)p, 0, 0, 0, NULL);
    rw_cbr *r = cbr_find(H64(cb));
    if (r) {
        r->binds++;
        uint8_t q = 0;
        while (q < r->npipe && r->pipes[q] != H64(p)) q++;
        if (q == r->npipe && q < RW_CB_PIPES && p) r->pipes[q] = H64(p), r->pbp[q] = b, r->npipe++;
    }
    dev_for_cb(cb)->bind(cb, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL rw_CmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size,
                                                     const void *data)
{
    push_put(cb, l, st, off, size, data);
    cbr_push(cb, off, size, data);
    dev_for_cb(cb)->push(cb, l, st, off, size, data);
}

static VKAPI_ATTR void VKAPI_CALL rw_CmdPushConstants2(VkCommandBuffer cb, const VkPushConstantsInfo *i)
{
    if (i) push_put(cb, i->layout, i->stageFlags, i->offset, i->size, i->pValues);
    if (i) cbr_push(cb, i->offset, i->size, i->pValues);
    dev_for_cb(cb)->push2(cb, i);
}

static VKAPI_ATTR void VKAPI_CALL rw_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n,
                                                          const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
    rw_cbr *r = cbr_find(H64(cb));
    if (r) {
        r->dsb++;
        for (uint32_t i = 0; sets && i < n; i++) {
            uint8_t q = 0;
            while (q < r->nset && r->sets[q] != H64(sets[i])) q++;
            if (q == r->nset && q < RW_CB_SETS && sets[i]) r->sets[q] = H64(sets[i]), r->nset++;
        }
    }
    dev_for_cb(cb)->bind_sets(cb, bp, l, first, n, sets, ndyn, dyn);
}

static VKAPI_ATTR void VKAPI_CALL rw_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *sec)
{
    rw_cbr *r = cbr_find(H64(cb));
    if (r) {
        r->nexec_all += n;
        for (uint32_t i = 0; sec && i < n; i++) {
            uint8_t q = 0;
            while (q < r->nexec && r->execs[q] != H64(sec[i])) q++;
            if (q == r->nexec && q < RW_CB_EXECS && sec[i]) r->execs[q] = H64(sec[i]), r->nexec++;
        }
    }
    dev_for_cb(cb)->exec(cb, n, sec);
}

static VKAPI_ATTR void VKAPI_CALL rw_CmdFillBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkDeviceSize size, uint32_t v)
{
    rw_cbr *r = cbr_find(H64(cb));
    if (r) r->fills++;
    dev_for_cb(cb)->fill(cb, b, off, size, v);
}

static VKAPI_ATTR void VKAPI_CALL rw_CmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy *rg)
{
    rw_cbr *r = cbr_find(H64(cb));
    if (r) r->copies++;
    dev_for_cb(cb)->copy(cb, src, dst, n, rg);
}

static void cbr_submitted(VkCommandBuffer cb, uint64_t now)
{
    rw_cbr *r = cbr_find(H64(cb));
    if (!r) return;
    __atomic_add_fetch(&r->subs, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&r->subs_all, 1, __ATOMIC_RELAXED);
    r->sub_ns = now;
}

static VKAPI_ATTR VkResult VKAPI_CALL rw_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    uint64_t now = now_ns();
    VkCommandBuffer any = VK_NULL_HANDLE;
    for (uint32_t i = 0; si && i < n; i++)
        for (uint32_t k = 0; si[i].pCommandBuffers && k < si[i].commandBufferCount; k++) {
            cbr_submitted(si[i].pCommandBuffers[k], now);
            if (!any) any = si[i].pCommandBuffers[k];
        }
    return (any ? dev_for_cb(any) : dev_for(VK_NULL_HANDLE))->submit(q, n, si, f);
}

static VKAPI_ATTR VkResult VKAPI_CALL rw_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    uint64_t now = now_ns();
    VkCommandBuffer any = VK_NULL_HANDLE;
    for (uint32_t i = 0; si && i < n; i++)
        for (uint32_t k = 0; si[i].pCommandBufferInfos && k < si[i].commandBufferInfoCount; k++) {
            cbr_submitted(si[i].pCommandBufferInfos[k].commandBuffer, now);
            if (!any) any = si[i].pCommandBufferInfos[k].commandBuffer;
        }
    return (any ? dev_for_cb(any) : dev_for(VK_NULL_HANDLE))->submit2(q, n, si, f);
}

static VKAPI_ATTR VkResult VKAPI_CALL rw_AllocateCommandBuffers(VkDevice dv, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
    const rw_dev *d = dev_for(dv);
    VkResult res = d->alloc_cb(dv, ai, out);
    if (res != VK_SUCCESS || !ai || !out) return res;
    uint16_t cmd = running(), pcmd = 0;
    char thr[16], pthr[16];
    thr_name(thr);
    memset(pthr, 0, sizeof(pthr));
    int pseen = 0;
    uint64_t ph = H64(ai->commandPool);
    for (int k = 0; k < RW_PROBE; k++) {
        const rw_pool *pl = &pools[(slot_of(ph, RW_POOLS) + k) & (RW_POOLS - 1)];
        if (ph && pl->pool == ph) {
            pcmd = pl->cmd, memcpy(pthr, pl->thr, 16), pseen = 1;
            break;
        }
    }
    uint64_t now = now_ns();
    for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
        rw_cbr *r = cbr_new(H64(out[i]));
        if (!r) continue;
        r->pool = ph, r->alloc_ns = now, r->alloc_cmd = cmd, r->dslot = (uint8_t)dev_slot(d);
        r->pool_cmd = pcmd, r->pool_seen = (uint8_t)pseen;
        memcpy(r->alloc_thr, thr, 16), memcpy(r->pool_thr, pthr, 16);
        __atomic_store_n(&r->cb, H64(out[i]), __ATOMIC_RELEASE);
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL rw_FreeCommandBuffers(VkDevice dv, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs)
{
    for (uint32_t i = 0; cbs && i < n; i++) {
        rw_cbr *r = cbr_find(H64(cbs[i]));
        if (r) __atomic_store_n(&r->cb, 0, __ATOMIC_RELEASE);
    }
    dev_for(dv)->free_cb(dv, pool, n, cbs);
}

static VKAPI_ATTR VkResult VKAPI_CALL rw_CreateCommandPool(VkDevice dv, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *out)
{
    VkResult res = dev_for(dv)->create_pool(dv, ci, a, out);
    if (res == VK_SUCCESS && out && *out) {
        uint64_t ph = H64(*out);
        rw_pool *best = &pools[slot_of(ph, RW_POOLS)];
        for (int k = 0; k < RW_PROBE; k++) {
            rw_pool *pl = &pools[(slot_of(ph, RW_POOLS) + k) & (RW_POOLS - 1)];
            if (!pl->pool) {
                best = pl;
                break;
            }
        }
        pthread_mutex_lock(&dev_lock);
        best->pool = ph, best->cmd = running();
        thr_name(best->thr);
        pthread_mutex_unlock(&dev_lock);
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL rw_DestroyCommandPool(VkDevice dv, VkCommandPool pool, const VkAllocationCallbacks *a)
{
    uint64_t ph = H64(pool);
    if (ph) {
        pthread_mutex_lock(&dev_lock);
        for (int k = 0; k < RW_PROBE; k++) {
            rw_pool *pl = &pools[(slot_of(ph, RW_POOLS) + k) & (RW_POOLS - 1)];
            if (pl->pool == ph) pl->pool = 0;
        }
        pthread_mutex_unlock(&dev_lock);
        for (uint32_t i = 0; cbrs && i < cbr_n; i++) /* its command buffers go with it */
            if (__atomic_load_n(&cbrs[i].cb, __ATOMIC_ACQUIRE) > 1 && cbrs[i].pool == ph) __atomic_store_n(&cbrs[i].cb, 0, __ATOMIC_RELEASE);
    }
    dev_for(dv)->destroy_pool(dv, pool, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL rw_CreateGraphicsPipelines(VkDevice dv, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                const VkAllocationCallbacks *a, VkPipeline *out)
{
    VkResult res = dev_for(dv)->create_gfx(dv, c, n, ci, a, out);
    if (out && res >= 0) {
        char thr[16];
        thr_name(thr);
        uint16_t cmd = running();
        for (uint32_t i = 0; i < n; i++)
            if (out[i]) pp_put(H64(out[i]), 0, cmd, thr);
    }
    return res;
}

static VKAPI_ATTR VkResult VKAPI_CALL rw_CreateComputePipelines(VkDevice dv, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                               const VkAllocationCallbacks *a, VkPipeline *out)
{
    VkResult res = dev_for(dv)->create_comp(dv, c, n, ci, a, out);
    if (out && res >= 0) {
        char thr[16];
        thr_name(thr);
        uint16_t cmd = running();
        for (uint32_t i = 0; i < n; i++)
            if (out[i]) pp_put(H64(out[i]), 1, cmd, thr);
    }
    return res;
}

static VKAPI_ATTR void VKAPI_CALL rw_DestroyPipeline(VkDevice dv, VkPipeline p, const VkAllocationCallbacks *a)
{
    rw_pp *r = pp_find(H64(p));
    if (r) __atomic_store_n(&r->p, 0, __ATOMIC_RELEASE);
    dev_for(dv)->destroy_pipe(dv, p, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL rw_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *b)
{
    VkResult r = dev_for(d)->create_buf(d, ci, a, b);
    if (r == VK_SUCCESS && b && *b && ci) {
        uint64_t h = (uint64_t)(uintptr_t)*b;
        rw_buf *e = &bufs[slot_of(h, RW_BUF_SLOTS)];
        __atomic_store_n(&e->h, 0, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        e->size = ci->size, e->addr = 0, e->dead_ns = 0, e->nm = 0, e->usage = (uint32_t)ci->usage;
        __atomic_store_n(&e->h, h, __ATOMIC_RELEASE);
    }
    return r;
}

/* A buffer the client named ahead (server_bufmap.c, called after the driver's create): the lines below say the name, the one the app
 * and the client's own logs hold, not the driver's handle. */
void vkb_rwho_buffer_named(uint64_t real, uint64_t name)
{
    if (!bufs || !real) return;
    rw_buf *e = &bufs[slot_of(real, RW_BUF_SLOTS)];
    if (__atomic_load_n(&e->h, __ATOMIC_ACQUIRE) == real) __atomic_store_n(&e->nm, name, __ATOMIC_RELAXED);
}
#define RW_NAME(b) ((b)->nm ? (b)->nm : (b)->h)

static VKAPI_ATTR VkDeviceAddress VKAPI_CALL rw_GetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo *i)
{
    VkDeviceAddress a = dev_for(d)->bda(d, i);
    if (a && i && i->buffer) {
        uint64_t h = (uint64_t)(uintptr_t)i->buffer;
        rw_buf *e = &bufs[slot_of(h, RW_BUF_SLOTS)];
        if (__atomic_load_n(&e->h, __ATOMIC_ACQUIRE) == h) {
            if (!e->addr) __atomic_add_fetch(&naddr, 1, __ATOMIC_RELAXED);
            e->addr = a;
        }
        uint64_t lo = __atomic_load_n(&span_lo, __ATOMIC_RELAXED), hi = __atomic_load_n(&span_hi, __ATOMIC_RELAXED);
        while (a < lo && !__atomic_compare_exchange_n(&span_lo, &lo, a, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        while (a > hi && !__atomic_compare_exchange_n(&span_hi, &hi, a, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        __atomic_store_n(&last_bda, a, __ATOMIC_RELAXED);
    }
    return a;
}

static VKAPI_ATTR void VKAPI_CALL rw_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a)
{
    if (b) {
        uint64_t h = (uint64_t)(uintptr_t)b;
        rw_buf *e = &bufs[slot_of(h, RW_BUF_SLOTS)];
        if (__atomic_load_n(&e->h, __ATOMIC_ACQUIRE) == h) e->dead_ns = now_ns();
    }
    dev_for(d)->destroy_buf(d, b, a);
}

static int env_on(void)
{
    const char *e = vkb_srv_env("VKBRIDGE_RWHO");
    return e && *e && *e != '0';
}

/* VKBRIDGE_RWHO_PROC: a comma list of process names (case not minded: Windows names); unset or empty: every process */
static int proc_wanted(const vkb_srv_table *t, const char **list)
{
    const char *l = vkb_srv_env("VKBRIDGE_RWHO_PROC");
    *list = l;
    if (!l || !*l) return 1;
    const char *name = t->proc ? t->proc->comm : "";
    size_t nl = strlen(name);
    for (const char *c = l; *c;) {
        while (*c == ',' || *c == ' ') c++;
        size_t len = strcspn(c, ", ");
        if (len && len == nl && !strncasecmp(c, name, len)) return 1;
        c += len;
    }
    return 0;
}

void vkb_rwho_device_init(vkb_srv_table *t)
{
    vkb_dispatch *r = &t->real;
    if (!env_on() || !vkb_ll_wanted()) return; /* the records it adds to are off with VKBRIDGE_LOST_REPORT=0 */
    if (!r->vkBeginCommandBuffer || !r->vkCmdBindPipeline || !r->vkCmdPushConstants || !r->vkCreateBuffer || !r->vkDestroyBuffer) return;
    const char *plist;
    if (!proc_wanted(t, &plist)) {
        VKB_INFO("rwho: a device of %s (pid %d) not recorded: not in VKBRIDGE_RWHO_PROC=%s", t->proc && t->proc->comm[0] ? t->proc->comm : "?",
                 t->proc ? t->proc->pid : 0, plist);
        return;
    }
    pthread_mutex_lock(&dev_lock);
    if (!ring) {
        uint32_t n = 16384;
        const char *s = vkb_srv_env_global("VKBRIDGE_RWHO_RING");
        if (s && atol(s) > 0) {
            long w = atol(s);
            n = 1024;
            while (n < w && n < 262144) n <<= 1;
        }
        const char *m = vkb_srv_env_global("VKBRIDGE_RWHO_MAX");
        if (m && atoi(m) > 0) rw_max = atoi(m);
        const char *cs = vkb_srv_env_global("VKBRIDGE_RWHO_CBS"), *ps = vkb_srv_env_global("VKBRIDGE_RWHO_PIPES");
        if (cs && atol(cs) > 0)
            for (cbr_n = 256; cbr_n < (uint32_t)atol(cs) && cbr_n < 262144;) cbr_n <<= 1;
        if (ps && atol(ps) > 0)
            for (pp_n = 1024; pp_n < (uint32_t)atol(ps) && pp_n < 262144;) pp_n <<= 1;
        ring = calloc(n, sizeof(*ring));
        bufs = calloc(RW_BUF_SLOTS, sizeof(*bufs));
        cbrs = calloc(cbr_n, sizeof(*cbrs));
        pps = calloc(pp_n, sizeof(*pps));
        if (!ring || !bufs || !cbrs || !pps) {
            free(ring), free(bufs), free(cbrs), free(pps);
            ring = NULL, bufs = NULL, cbrs = NULL, pps = NULL;
            pthread_mutex_unlock(&dev_lock);
            VKB_WARN("rwho: no memory for its tables: off");
            return;
        }
        ring_mask = n - 1;
    }
    int slot = 0;
    while (slot < ndevs && devs[slot].t) slot++; /* a slot freed at a vkDestroyDevice, else a new one */
    if (slot == RW_DEVS) {
        pthread_mutex_unlock(&dev_lock);
        VKB_WARN("rwho: %d devices hooked and alive: this one (%s) not recorded; VKBRIDGE_RWHO_PROC=<the game's process name> hooks only "
                 "the game's",
                 RW_DEVS, t->proc && t->proc->comm[0] ? t->proc->comm : "?");
        return;
    }
    rw_dev *d = &devs[slot]; /* free: t is NULL, so no reader takes it while it is filled */
    memset(d, 0, sizeof(*d));
    d->dev = t->device;
#define HOOK(fn, w, slot) (d->slot = r->fn, r->fn = w)
    HOOK(vkBeginCommandBuffer, rw_BeginCommandBuffer, begin);
    HOOK(vkCmdBindPipeline, rw_CmdBindPipeline, bind);
    HOOK(vkCmdPushConstants, rw_CmdPushConstants, push);
    if (r->vkCmdPushConstants2) HOOK(vkCmdPushConstants2, rw_CmdPushConstants2, push2);
    HOOK(vkCreateBuffer, rw_CreateBuffer, create_buf);
    if (r->vkGetBufferDeviceAddress) HOOK(vkGetBufferDeviceAddress, rw_GetBufferDeviceAddress, bda);
    HOOK(vkDestroyBuffer, rw_DestroyBuffer, destroy_buf);
    /* the command buffer and pipeline records: each only where the driver has the call */
    if (r->vkAllocateCommandBuffers) HOOK(vkAllocateCommandBuffers, rw_AllocateCommandBuffers, alloc_cb);
    if (r->vkFreeCommandBuffers) HOOK(vkFreeCommandBuffers, rw_FreeCommandBuffers, free_cb);
    if (r->vkCreateCommandPool) HOOK(vkCreateCommandPool, rw_CreateCommandPool, create_pool);
    if (r->vkDestroyCommandPool) HOOK(vkDestroyCommandPool, rw_DestroyCommandPool, destroy_pool);
    if (r->vkCmdBindDescriptorSets) HOOK(vkCmdBindDescriptorSets, rw_CmdBindDescriptorSets, bind_sets);
    if (r->vkCmdExecuteCommands) HOOK(vkCmdExecuteCommands, rw_CmdExecuteCommands, exec);
    if (r->vkQueueSubmit) HOOK(vkQueueSubmit, rw_QueueSubmit, submit);
    if (r->vkQueueSubmit2) HOOK(vkQueueSubmit2, rw_QueueSubmit2, submit2);
    if (r->vkCreateGraphicsPipelines) HOOK(vkCreateGraphicsPipelines, rw_CreateGraphicsPipelines, create_gfx);
    if (r->vkCreateComputePipelines) HOOK(vkCreateComputePipelines, rw_CreateComputePipelines, create_comp);
    if (r->vkDestroyPipeline) HOOK(vkDestroyPipeline, rw_DestroyPipeline, destroy_pipe);
    if (r->vkCmdFillBuffer) HOOK(vkCmdFillBuffer, rw_CmdFillBuffer, fill);
    if (r->vkCmdCopyBuffer) HOOK(vkCmdCopyBuffer, rw_CmdCopyBuffer, copy);
#undef HOOK
    __atomic_store_n(&d->t, t, __ATOMIC_RELEASE); /* published: its saved calls are in */
    if (slot == ndevs) __atomic_store_n(&ndevs, ndevs + 1, __ATOMIC_RELEASE);
    __atomic_store_n(&vkb_rwho_on, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&dev_lock);
}

/* After the driver's vkDestroyDevice: the device's slot is free again (nothing calls through its table any more). */
void vkb_rwho_device_destroy(const vkb_srv_table *t)
{
    if (!t || !vkb_rwho_installed(t)) return;
    pthread_mutex_lock(&dev_lock);
    for (int i = 0; i < ndevs; i++)
        if (devs[i].t == t) __atomic_store_n(&devs[i].t, NULL, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&dev_lock);
}

int vkb_rwho_installed(const vkb_srv_table *t)
{
    return t && t->real.vkCmdPushConstants == rw_CmdPushConstants;
}

void vkb_rwho_said_on(const vkb_srv_table *t)
{
    VKB_INFO("device %u: rwho on (VKBRIDGE_RWHO=1): binds, push constants and buffer device addresses recorded beneath every layer "
             "(a ring of %u events, %u buffer slots, %u command buffer records, %u pipeline records: %zu KiB server-wide); GPU READ fault "
             "lines get a record naming the pipelines and pushed values (at most %d a run)",
             t->id, ring_mask + 1, RW_BUF_SLOTS, cbr_n, pp_n,
             ((size_t)(ring_mask + 1) * sizeof(rw_ev) + RW_BUF_SLOTS * sizeof(rw_buf) + cbr_n * sizeof(rw_cbr) + pp_n * sizeof(rw_pp) +
              sizeof(pools) + sizeof(devs)) / 1024,
             rw_max);
}

int vkb_rwho_max(void) { return rw_max; }

uint64_t vkb_rwho_test_last_bda(void) { return __atomic_load_n(&last_bda, __ATOMIC_RELAXED); }

/* ------------------------------------------------------------------ the record */

static int ev_get(uint64_t s, rw_ev *out)
{
    rw_ev *e = &ring[s & ring_mask];
    if (__atomic_load_n(&e->seq, __ATOMIC_ACQUIRE) != s + 1) return 0;
    *out = *e;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&e->seq, __ATOMIC_RELAXED) == s + 1;
}

/* 3 exact, 2 the same 64-byte line, 1 the VA up to 4 KiB above the value (a field offset); 0 none */
static int match(uint64_t v, uint64_t va)
{
    if (!v) return 0;
    if (v == va) return 3;
    if ((v & ~63ull) == (va & ~63ull)) return 2;
    if (v < va && va - v < 4096) return 1;
    return 0;
}
static const char *const match_names[4] = {"", "base+off", "line", "exact"};

/* The strongest match of a push event: its byte (absolute push offset), width and value; 0 none. From byte *from on. */
static int ev_match(const rw_ev *e, uint64_t va, uint32_t *from, uint32_t *at, int *bits, uint64_t *val)
{
    for (uint32_t k = *from; k + 4 <= e->n; k += 4) {
        uint32_t v32;
        memcpy(&v32, e->data + k, 4);
        int m32 = va <= 0xffffffffull ? match(v32, va) : 0, m64 = 0;
        uint64_t v64 = 0;
        if (k + 8 <= e->n) {
            memcpy(&v64, e->data + k, 8);
            m64 = match(v64, va);
        }
        if (m64 || m32) {
            *at = e->off + k, *from = k + 4;
            if (m64 >= m32) *bits = 64, *val = v64;
            else *bits = 32, *val = v32;
            return m64 >= m32 ? m64 : m32;
        }
    }
    *from = e->n;
    return 0;
}

static const char *cmd_nm(uint16_t c1) { return c1 && c1 - 1u < VKB_CMD_COUNT && vkb_cmd_names[c1 - 1] ? vkb_cmd_names[c1 - 1] : "?"; }

/* "the app's <request>" when the running request is one of its own (own_a/own_b), else the bridge's */
static void who(uint16_t c1, const char *thr, int own_a, int own_b, char *b, size_t n)
{
    if (!c1) snprintf(b, n, "the bridge's own thread '%s'", thr && thr[0] ? thr : "?");
    else if ((int)c1 - 1 == own_a || (int)c1 - 1 == own_b) snprintf(b, n, "the app's %s", cmd_nm(c1));
    else snprintf(b, n, "the bridge, inside the app's %s", cmd_nm(c1));
}

static const char *stg_nm(uint32_t s)
{
    switch (s) {
    case VK_SHADER_STAGE_VERTEX_BIT: return "vs";
    case VK_SHADER_STAGE_FRAGMENT_BIT: return "fs";
    case VK_SHADER_STAGE_COMPUTE_BIT: return "cs";
    case VK_SHADER_STAGE_GEOMETRY_BIT: return "gs";
    case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: return "tcs";
    case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: return "tes";
    default: return "stage";
    }
}

/* A pipeline: its stage hashes and who made it (rwho's table), else the compile guard's table, else not seen made */
static void pipe_name(uint64_t p, int bp, char *out, size_t cap)
{
    static const char *const kinds[3] = {"graphics", "compute", "other"};
    char h[200], w[160];
    if (!p) {
        snprintf(out, cap, "no %s pipeline", kinds[bp < 3 ? bp : 2]);
        return;
    }
    const rw_pp *r = pp_find(p);
    rw_pp c;
    if (r) {
        c = *r;
        if (__atomic_load_n(&r->p, __ATOMIC_ACQUIRE) != p) r = NULL;
    }
    if (r) {
        int n = 0;
        uint8_t nh = c.nh > 3 ? 3 : c.nh;
        h[0] = 0;
        for (uint8_t k = 0; k < nh && n >= 0 && (size_t)n < sizeof(h); k++)
            n += snprintf(h + n, sizeof(h) - (size_t)n, "%s%s h-%016llx", k ? " " : "", stg_nm(c.stg[k]), (unsigned long long)c.h[k]);
        if (!nh) snprintf(h, sizeof(h), "no stage hashes: not made through the compile guard");
        if (c.req_seen && c.req_cmd != c.cmd) { /* asked for in one place, made by the driver in another (the compile thread) */
            char m[160];
            who(c.req_cmd, "", VKB_CMD_vkCreateGraphicsPipelines, VKB_CMD_vkCreateComputePipelines, w, sizeof(w));
            if (c.req_cmd == 0) snprintf(w, sizeof(w), "a thread of the bridge's own");
            who(c.cmd, c.thr, VKB_CMD_vkCreateGraphicsPipelines, VKB_CMD_vkCreateComputePipelines, m, sizeof(m));
            snprintf(out, cap, "%s pipeline %#llx (%s, made for %s, by the driver in %s)", kinds[bp < 3 ? bp : 2], (unsigned long long)p, h, w, m);
        } else {
            who(c.cmd, c.thr, VKB_CMD_vkCreateGraphicsPipelines, VKB_CMD_vkCreateComputePipelines, w, sizeof(w));
            snprintf(out, cap, "%s pipeline %#llx (%s, made in %s)", kinds[bp < 3 ? bp : 2], (unsigned long long)p, h, w);
        }
    } else if (vkb_ll_pipe_hashes(p, h, sizeof(h)))
        snprintf(out, cap, "%s pipeline %#llx (%s, not in rwho's pipeline table)", kinds[bp < 3 ? bp : 2], (unsigned long long)p, h);
    else
        snprintf(out, cap, "%s pipeline %#llx (not seen made: in no pipeline table)", kinds[bp < 3 ? bp : 2], (unsigned long long)p);
}

static void say_buffers(uint32_t id, uint64_t va)
{
    const rw_buf *in = NULL, *below = NULL, *dead = NULL;
    rw_buf c;
    static rw_buf keep[3]; /* under the caller's lock */
    for (uint32_t i = 0; i < RW_BUF_SLOTS; i++) {
        const rw_buf *e = &bufs[i];
        uint64_t h = __atomic_load_n(&e->h, __ATOMIC_ACQUIRE);
        if (!h) continue;
        c = *e;
        if (__atomic_load_n(&e->h, __ATOMIC_RELAXED) != h || !c.addr) continue;
        if (va >= c.addr && va - c.addr < c.size) {
            if (!c.dead_ns) keep[0] = c, in = &keep[0];
            else if (!dead || c.dead_ns > dead->dead_ns) keep[1] = c, dead = &keep[1];
        } else if (!c.dead_ns && c.addr <= va && (!below || c.addr > below->addr)) keep[2] = c, below = &keep[2];
    }
    uint64_t now = now_ns();
    if (in)
        VKB_INFO("rwho, device %u:   buffers: %#llx is inside buffer %#llx (%llu bytes, usage %#x, device address %#llx + %#llx, live)", id,
                (unsigned long long)va, (unsigned long long)RW_NAME(in), (unsigned long long)in->size, in->usage, (unsigned long long)in->addr,
                (unsigned long long)(va - in->addr));
    else if (dead)
        VKB_INFO("rwho, device %u:   buffers: %#llx is inside buffer %#llx DESTROYED %.3f s before this record (%llu bytes, usage %#x, device "
                "address %#llx + %#llx)",
                id, (unsigned long long)va, (unsigned long long)RW_NAME(dead), (now - dead->dead_ns) / 1e9, (unsigned long long)dead->size, dead->usage,
                (unsigned long long)dead->addr, (unsigned long long)(va - dead->addr));
    else {
        char nb[200] = "none";
        if (below)
            snprintf(nb, sizeof(nb), "buffer %#llx at %#llx (%llu bytes, ends %#llx below it)", (unsigned long long)RW_NAME(below),
                     (unsigned long long)below->addr, (unsigned long long)below->size,
                     (unsigned long long)(va - (below->addr + below->size)));
        uint64_t lo = __atomic_load_n(&span_lo, __ATOMIC_RELAXED), hi = __atomic_load_n(&span_hi, __ATOMIC_RELAXED);
        VKB_INFO("rwho, device %u:   buffers: no buffer handed out holds %#llx; nearest below: %s; addresses handed out span %#llx..%#llx "
                "(%u buffer(s) with an address)",
                id, (unsigned long long)va, nb, (unsigned long long)(lo == ~0ull ? 0 : lo), (unsigned long long)hi,
                __atomic_load_n(&naddr, __ATOMIC_RELAXED));
    }
    if (in && dead)
        VKB_INFO("rwho, device %u:   buffers: and a destroyed buffer %#llx held it too (destroyed %.3f s before this record)", id,
                (unsigned long long)RW_NAME(dead), (now - dead->dead_ns) / 1e9);
}

/* The events of one command buffer's recording that the submission at sub_ns got: from its last begin before it. Indices into
 * evs (oldest first) into idx; their count. *begun: 1 if its begin is in the ring. */
static uint32_t cb_events(const rw_ev *evs, uint32_t n, uint64_t cb, uint64_t sub_ns, uint32_t *idx, uint32_t cap, int *begun)
{
    uint32_t k = 0;
    *begun = 0;
    for (int64_t i = (int64_t)n - 1; i >= 0; i--) {
        const rw_ev *e = &evs[i];
        if (e->cb != cb || e->t_ns > sub_ns) continue;
        if (e->kind == EV_BEGIN) {
            *begun = 1;
            break;
        }
        if (k < cap) idx[k++] = (uint32_t)i;
    }
    for (uint32_t a = 0, b = k ? k - 1 : 0; a < b; a++, b--) {
        uint32_t x = idx[a];
        idx[a] = idx[b], idx[b] = x;
    }
    return k;
}

static void words(const rw_ev *e, char *out, size_t cap)
{
    int n = 0;
    out[0] = 0;
    for (uint32_t k = 0; k + 4 <= e->n && k < 64 && n >= 0 && (size_t)n < cap; k += 4) {
        uint32_t v;
        memcpy(&v, e->data + k, 4);
        n += snprintf(out + n, cap - (size_t)n, "%s%08x", k ? " " : "", v);
    }
    if (e->n > 64 && n >= 0 && (size_t)n < cap) snprintf(out + n, cap - (size_t)n, " ...");
}

/* The buffers with a device address, sorted by it (for naming pushed addresses), from the table as it is now; their count */
static int buf_cmp(const void *a, const void *b)
{
    const rw_buf *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}
static uint32_t bufs_sorted(rw_buf **out)
{
    *out = NULL;
    uint32_t n = 0;
    rw_buf *v = malloc(sizeof(*v) * RW_BUF_SLOTS);
    if (!v) return 0;
    for (uint32_t i = 0; i < RW_BUF_SLOTS; i++) {
        uint64_t h = __atomic_load_n(&bufs[i].h, __ATOMIC_ACQUIRE);
        if (!h) continue;
        v[n] = bufs[i];
        if (__atomic_load_n(&bufs[i].h, __ATOMIC_RELAXED) == h && v[n].addr) n++;
    }
    qsort(v, n, sizeof(*v), buf_cmp);
    *out = v;
    return n;
}
/* "inside buffer <h> + <off>, live|DESTROYED" or "no buffer holds it": a live one first */
static void addr_name(const rw_buf *v, uint32_t n, uint64_t a, char *out, size_t cap)
{
    uint32_t lo = 0, hi = n; /* the first with addr > a */
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (v[m].addr <= a) lo = m + 1;
        else hi = m;
    }
    const rw_buf *dead = NULL;
    for (uint32_t k = lo, seen = 0; k > 0 && seen < 64; k--, seen++) {
        const rw_buf *b = &v[k - 1];
        if (a - b->addr >= b->size) continue;
        if (!b->dead_ns) {
            snprintf(out, cap, "inside buffer %#llx + 0x%llx, live", (unsigned long long)RW_NAME(b), (unsigned long long)(a - b->addr));
            return;
        }
        if (!dead) dead = b;
    }
    if (dead) snprintf(out, cap, "inside buffer %#llx + 0x%llx, DESTROYED", (unsigned long long)RW_NAME(dead), (unsigned long long)(a - dead->addr));
    else snprintf(out, cap, "no buffer handed out holds it");
}

/* A command buffer's last recording (its record beside the ring), three lines; ind: the indent */
static void say_cb(uint32_t id, uint64_t cb, uint64_t va, uint64_t line_ns, const rw_buf *bv, uint32_t nb, const char *ind, int depth)
{
    const rw_cbr *r = cbr_find(cb);
    rw_cbr c;
    if (r) {
        c = *r;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&r->cb, __ATOMIC_RELAXED) != cb) r = NULL;
    }
    if (!r) {
        VKB_INFO("rwho, device %u: %sits last recording: no record (made before rwho, or its record reused: VKBRIDGE_RWHO_CBS, now %u)", id, ind, cbr_n);
        return;
    }
    char wb[256], wa[200], wp[200], line[1600]; /* wb: its text + who() up to 159 */
    if (!c.begins) snprintf(wb, sizeof(wb), "never begun since rwho saw it made");
    else {
        char w[160];
        if (c.begin_app) snprintf(w, sizeof(w), "the app's %s", cmd_nm(c.begin_cmd));
        else who(c.begin_cmd, c.begin_thr, -1, -1, w, sizeof(w));
        snprintf(wb, sizeof(wb), "begun %u time(s), the last %.3f s before the line, in %s", c.begins,
                 line_ns > c.begin_ns ? (line_ns - c.begin_ns) / 1e9 : 0.0, w);
    }
    if (c.alloc_ns) who(c.alloc_cmd, c.alloc_thr, VKB_CMD_vkAllocateCommandBuffers, -1, wa, sizeof(wa));
    else snprintf(wa, sizeof(wa), "a call rwho did not see (beneath it, or before it)");
    if (c.pool_seen) who(c.pool_cmd, c.pool_thr, VKB_CMD_vkCreateCommandPool, -1, wp, sizeof(wp));
    else snprintf(wp, sizeof(wp), "a call rwho did not see");
    uint32_t scmds = 0, sbytes = 0, sdraws = 0, sdisp = 0;
    double sage = 0;
    int sknown = vkb_ll_cb_last((VkCommandBuffer)(uintptr_t)cb, &scmds, &sbytes, &sdraws, &sdisp, &sage);
    /* The client's own (client/syncmirror.c): the fence/timeline mirror's command buffers come over the wire as the app's do, are
     * recorded once with SIMULTANEOUS_USE (a fill or a copy and barriers) and appended to every fence/timeline submit. */
    int mirror = (c.bflags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) && !c.binds && !c.pushes && !c.dsb && !c.nexec_all &&
                 (c.fills || c.copies) && (!sknown || (!sdraws && !sdisp));
    VKB_INFO("rwho, device %u: %sits last recording: %s; submitted %u time(s) since (%u resubmission(s) without re-recording), %u in all; "
             "command buffer made in %s, its pool in %s; begun with usage flags %#x%s",
             id, ind, wb, c.subs, c.subs > 1 ? c.subs - 1 : 0, c.subs_all, wa, wp, c.bflags,
             mirror ? "; the shape of the client's own fence/timeline mirror command buffer (client/syncmirror.c: recorded once, "
                      "SIMULTANEOUS_USE, a fill or copy and barriers, appended to fence/timeline submits)"
                    : "");
    int w = snprintf(line, sizeof(line), "%u pipeline bind(s) (", c.binds);
    for (uint8_t q = 0; q < c.npipe && q < RW_CB_PIPES && w >= 0 && (size_t)w < sizeof(line); q++) {
        char pn[300];
        pipe_name(c.pipes[q], c.pbp[q], pn, sizeof(pn));
        w += snprintf(line + w, sizeof(line) - (size_t)w, "%s%s", q ? ", " : "", pn);
    }
    if (!c.npipe && w >= 0 && (size_t)w < sizeof(line)) w += snprintf(line + w, sizeof(line) - (size_t)w, "none");
    if (w >= 0 && (size_t)w < sizeof(line)) w += snprintf(line + w, sizeof(line) - (size_t)w, "), %u descriptor-set bind(s) (", c.dsb);
    for (uint8_t q = 0; q < c.nset && q < RW_CB_SETS && w >= 0 && (size_t)w < sizeof(line); q++)
        w += snprintf(line + w, sizeof(line) - (size_t)w, "%sset %#llx", q ? ", " : "", (unsigned long long)c.sets[q]);
    if (!c.nset && w >= 0 && (size_t)w < sizeof(line)) w += snprintf(line + w, sizeof(line) - (size_t)w, "none");
    if (w >= 0 && (size_t)w < sizeof(line))
        w += snprintf(line + w, sizeof(line) - (size_t)w, "), %u push(es) of %u byte(s) (hash %08x), %u fill(s), %u copy(ies), %u secondary command buffer(s) run",
                      c.pushes, c.push_bytes, c.push_hash, c.fills, c.copies, c.nexec_all);
    for (uint8_t q = 0; q < c.nexec && q < RW_CB_EXECS && w >= 0 && (size_t)w < sizeof(line); q++)
        w += snprintf(line + w, sizeof(line) - (size_t)w, "%s%#llx", q ? ", " : " (", (unsigned long long)c.execs[q]);
    if (c.nexec && w >= 0 && (size_t)w < sizeof(line)) w += snprintf(line + w, sizeof(line) - (size_t)w, ")");
    if (w >= 0 && (size_t)w < sizeof(line)) {
        if (sknown)
            snprintf(line + w, sizeof(line) - (size_t)w, "; its stream at its last vkEndCommandBuffer: %u command(s), %u draw(s), %u dispatch(es)", scmds,
                     sdraws, sdisp);
        else snprintf(line + w, sizeof(line) - (size_t)w, "; its stream: not in the stream table");
    }
    VKB_INFO("rwho, device %u: %sits last recording holds: %s", id, ind, line);
    /* the pushed device addresses, and the VA against everything pushed */
    w = snprintf(line, sizeof(line), "its last recording's pushed device addresses (%u in all): ", c.nval_all);
    const char *exact = NULL;
    for (uint8_t q = 0; q < c.nval && q < RW_CB_VALS && w >= 0 && (size_t)w < sizeof(line); q++) {
        char an[160];
        addr_name(bv, nb, c.vals[q], an, sizeof(an));
        w += snprintf(line + w, sizeof(line) - (size_t)w, "%s0x%016llx at byte %u (%s)", q ? ", " : "", (unsigned long long)c.vals[q], c.valat[q], an);
        if (c.vals[q] == va) exact = "exact";
    }
    if (!c.nval && w >= 0 && (size_t)w < sizeof(line)) w += snprintf(line + w, sizeof(line) - (size_t)w, "none");
    int on_line = bl_has(c.bl_line, va & ~63ull), on_page = bl_has(c.bl_page, va >> 12) || ((va >> 12) && bl_has(c.bl_page, (va >> 12) - 1));
    if (w >= 0 && (size_t)w < sizeof(line))
        snprintf(line + w, sizeof(line) - (size_t)w, "; the VA %#llx: %s", (unsigned long long)va,
                 exact ? "EXACTLY a pushed 64-bit value above"
                 : on_line ? "a pushed value may lie on its 64-byte line (a filter: may)"
                 : on_page ? "no pushed value on its 64-byte line (certain); one may lie up to 4 KiB below it (a filter: may)"
                           : "no pushed value on its 64-byte line or up to 4 KiB below it (certain)");
    VKB_INFO("rwho, device %u: %s%s", id, ind, line);
    for (uint8_t q = 0; depth == 0 && q < c.nexec && q < RW_CB_EXECS; q++) {
        VKB_INFO("rwho, device %u: %s  secondary command buffer %#llx it runs:", id, ind, (unsigned long long)c.execs[q]);
        say_cb(id, c.execs[q], va, line_ns, bv, nb, "        ", 1);
    }
}

void vkb_rwho_explain(uint32_t id, int pid, const char *comm, uint64_t va, const char *src, const vkb_rwho_sub *subs, uint32_t nsub,
                      uint64_t line_ns)
{
    if (!ring) return;
    uint64_t h = __atomic_load_n(&head, __ATOMIC_ACQUIRE), size = (uint64_t)ring_mask + 1, from = h > size ? h - size : 0;
    rw_ev *evs = malloc(sizeof(*evs) * (size_t)(h - from + 1));
    uint32_t *idx = malloc(sizeof(*idx) * (size_t)(h - from + 1));
    if (!evs || !idx) {
        free(evs), free(idx);
        VKB_WARN("rwho, device %u: no memory for the record", id);
        return;
    }
    uint32_t n = 0;
    for (uint64_t s = from; s < h; s++)
        if (ev_get(s, &evs[n])) n++;
    rw_buf *bv = NULL;
    uint32_t nb = bufs_sorted(&bv);
    VKB_ERR("rwho, device %u (pid %d, %s): READ fault at %#llx (%s); %u submission(s) in flight looked at; %u event(s) in the ring "
            "(%.3f s, the newest %.3f s before the line)",
            id, pid, comm && *comm ? comm : "?", (unsigned long long)va, src, nsub, n,
            n ? (evs[n - 1].t_ns - evs[0].t_ns) / 1e9 : 0.0, n && line_ns > evs[n - 1].t_ns ? (line_ns - evs[n - 1].t_ns) / 1e9 : 0.0);
    uint32_t shown = 0;
    for (uint32_t si = 0; si < nsub; si++) {
        const vkb_rwho_sub *s = &subs[si];
        for (uint32_t c = 0; c < s->ncb && c < VKB_LL_CBS; c++) {
            if (!s->cb[c]) continue;
            int begun = 0;
            uint32_t k = cb_events(evs, n, s->cb[c], s->t_ns, idx, n, &begun);
            uint64_t pl[RW_PIPES];
            uint8_t pbp[RW_PIPES];
            uint32_t np = 0, npush = 0;
            for (uint32_t j = 0; j < k; j++) {
                const rw_ev *e = &evs[idx[j]];
                if (e->kind == EV_PUSH) npush++;
                if (e->kind != EV_BIND || !e->obj) continue;
                uint32_t q = 0;
                while (q < np && pl[q] != e->obj) q++;
                if (q == np && np < RW_PIPES) pl[np] = e->obj, pbp[np] = e->bp, np++;
            }
            char line[1400];
            int w = snprintf(line, sizeof(line), "submission %u (%s), command buffer %#llx: %u event(s) since its begin%s, %u push(es); pipelines:",
                             s->seq, s->state, (unsigned long long)s->cb[c], k, begun ? "" : " (its begin is older than the ring)", npush);
            for (uint32_t q = 0; q < np && w >= 0 && (size_t)w < sizeof(line); q++) {
                char pn[240];
                pipe_name(pl[q], pbp[q], pn, sizeof(pn));
                w += snprintf(line + w, sizeof(line) - (size_t)w, "%s %s", q ? "," : "", pn);
            }
            if (!np && w >= 0 && (size_t)w < sizeof(line)) snprintf(line + w, sizeof(line) - (size_t)w, " none bound in it");
            VKB_INFO("rwho, device %u:   %s", id, line);
            say_cb(id, s->cb[c], va, line_ns, bv, nb, "    ", 0);
            /* the pushes whose values match, with the pipeline bound at that point */
            uint64_t bound[3] = {0, 0, 0};
            uint32_t mcb = 0, more = 0;
            for (uint32_t j = 0; j < k; j++) {
                const rw_ev *e = &evs[idx[j]];
                if (e->kind == EV_BIND) {
                    bound[e->bp < 3 ? e->bp : 2] = e->obj;
                    continue;
                }
                if (e->kind != EV_PUSH) continue;
                uint32_t pos = 0, at;
                int bits;
                uint64_t val;
                int m;
                while ((m = ev_match(e, va, &pos, &at, &bits, &val))) {
                    if (mcb >= RW_MATCH_CB || shown >= RW_MATCH_REC) {
                        more++;
                        continue;
                    }
                    int bp = (e->stages & VK_SHADER_STAGE_COMPUTE_BIT) ? 1 : 0;
                    char pn[240], ws[200], vs[24];
                    pipe_name(bound[bp], bp, pn, sizeof(pn));
                    words(e, ws, sizeof(ws));
                    if (bits == 64) snprintf(vs, sizeof(vs), "0x%016llx", (unsigned long long)val);
                    else snprintf(vs, sizeof(vs), "0x%08llx", (unsigned long long)val);
                    VKB_INFO("rwho, device %u:     MATCH %s: push byte %u holds %s (%d-bit; a push of %u bytes at byte %u, layout %#llx, stages %#x) "
                            "while %s was bound; the push's words: %s",
                            id, match_names[m], at, vs, bits, e->n, e->off, (unsigned long long)e->obj, e->stages, pn, ws);
                    mcb++, shown++;
                }
            }
            if (more) VKB_INFO("rwho, device %u:     and %u more matching value(s) in it, not shown", id, more);
            if (!mcb && !more)
                VKB_INFO("rwho, device %u:     no pushed value in it equals %#llx (exact, the same 64-byte line, or up to 4 KiB below it)", id,
                        (unsigned long long)va);
        }
    }
    /* the base rate: the same test over every push in the ring */
    uint32_t pushes = 0, hits = 0;
    uint64_t hcb[8];
    uint32_t nhcb = 0;
    for (uint32_t j = 0; j < n; j++) {
        if (evs[j].kind != EV_PUSH) continue;
        pushes++;
        uint32_t pos = 0, at;
        int bits;
        uint64_t val;
        if (ev_match(&evs[j], va, &pos, &at, &bits, &val)) {
            hits++;
            uint32_t q = 0;
            while (q < nhcb && hcb[q] != evs[j].cb) q++;
            if (q == nhcb && nhcb < 8) hcb[nhcb++] = evs[j].cb;
        }
    }
    VKB_INFO("rwho, device %u:   base rate: %u of %u push event(s) in the whole ring hold a matching value (in %u%s command buffer(s))", id, hits,
            pushes, nhcb, nhcb == 8 ? " or more" : "");
    say_buffers(id, va);
    free(bv);
    free(evs);
    free(idx);
}
