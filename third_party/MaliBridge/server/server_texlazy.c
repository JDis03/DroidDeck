/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * TEXLAZY: a texture the game only samples gets its GPU memory at its first use (VKBRIDGE_TEXLAZY, off by default).
 *
 * Why: on Mali the GPU's memory is the phone's RAM and cannot be swapped. A DXVK game loads every texture of a level at once; the
 * texture census (server_texcensus.c, Sekiro on the X826B) found 54-70 % of 894 MB of sampled-only textures never used minutes later.
 * On an 8 GB phone the load burst is what the low-memory killer ends games for.
 *
 * How: DXVK gives a texture memory of its own when the driver prefers it (dxvk_memory.cpp; the client says so for these textures under
 * this switch: client/memory.c tex_ded_hint, at most 2048 live). Such an allocation (VkMemoryDedicatedAllocateInfo naming an eligible
 * image) is answered with a stand-in VkDeviceMemory and its vkBindImageMemory with success; the driver makes nothing. The image itself is
 * real from its create (unbound). Views of it are stand-in handles too (Vulkan allows no view of an unbound image), kept with their create
 * info. Uploads into it (vkCmdCopyBufferToImage(2) from memory the server can read, vkCmdClearColorImage) are kept as steps: at the
 * command buffer's submit the bytes are read from the staging memory (as TEXCOMPRESS reads them) and appended to a file in the cache
 * dir (<cache dir>/texlazy, O_TMPFILE: no name, nothing else can change it, gone with the process) by a worker thread; until written
 * they are in RAM. Barriers naming it are left out (their last layout kept).
 * First use = any call that would hand the image or one of its views to the driver: a descriptor write, template update, push or push
 * template naming one of its views, a copy/blit/resolve/readback from it, a write into it other than the kept uploads, a wait-events
 * barrier. Then, before the call goes on: the real allocation (the kept allocate info) and bind through every layer beneath (the BC
 * emulation sees a normal bind), the real views, and the kept steps replayed in order into the image on the GPU through the layers
 * beneath (BC sources go through the same transcode as at load: the same texels by construction), in a command buffer of our own
 * submitted to the app's first queue and NOT waited for (the app's command buffer that samples it is submitted to that queue later;
 * the upload's last barrier covers everything after it in submission order); then the layout DXVK last asked for. Steps still in a command buffer not yet submitted are replayed in front of that
 * buffer's submit, on its queue. Stand-in views in later writes are swapped for the real ones (a tag check per image descriptor).
 * When: VKBRIDGE_TEXLAZY=1 on phones under 8.3 GB of RAM while memory is low (MemAvailable under an eighth of RAM) and the cache dir
 * has 2 GB free; a texture allocated otherwise is made as today, and waiting ones are made in the background, at most one per 10 ms,
 * once memory is fine. VKBRIDGE_TEXLAZY=force: always defer (tests, G2's forced low memory). Off (unset/0, or 1 on a phone with more
 * RAM): nothing installed.
 * Cost: a first-use hitch (allocation, bind, views, file read, GPU copy; the 'texlazy:' line every 10 s gives make ms p50/p99), and
 * flash writes of the waiting bytes. A first-use allocation that fails is tried once more; failing again, the texture's views become
 * views of a 4x4 stand-in (zeros; undefined for compressed formats, which cannot be cleared) (logged) and no texture waits on that
 * device any more.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define TL_BUCKETS 4096
#define TL_MIN_BYTES ((uint64_t)256 << 10)
#define TL_TAG_MEM 0x7ea1ull  /* bits 48-63 of a stand-in VkDeviceMemory: never a pointer (user VAs are < 2^48, MTE/TBI tags sit higher) */
#define TL_TAG_VIEW 0x7ea2ull
#define TL_SAMPLES 1024
/* uploads in flight before a first use waits for the oldest: Sekiro (X826B, G2 12-09) filled 8 slots 20-29 times a run, ~410 first uses */
#define TL_SLOTS 32

typedef struct tl_blob { /* a kept upload's bytes: in RAM until written, then in the file */
    uint8_t *ram;
    uint64_t off, len;
    int in_file, queued, dead;
    struct tl_blob *qnext;
} tl_blob;

enum { OP_COPY, OP_CLEAR };
typedef struct tl_op {
    int kind;
    VkCommandBuffer cb;    /* recorded there and not submitted yet (0: submitted) */
    VkDeviceMemory src;    /* OP_COPY: the staging memory, read at the submit */
    VkDeviceSize src_off;  /* the buffer's offset in it */
    uint32_t n;
    VkBufferImageCopy *r;  /* OP_COPY: bufferOffset = in the buffer until submitted, then in the blob */
    VkImageSubresourceRange *rg; /* OP_CLEAR */
    VkClearColorValue clear;
    tl_blob *blob;
} tl_op;

struct tl_view;
typedef struct tl_img {
    VkImage i;
    uint64_t bytes;
    VkFormat fmt;
    uint32_t w, h, mips, layers, flags;
    int state;             /* S_ELIG: eligible, not bound yet; S_WAIT; S_MADE */
    const char *why;       /* S_ELIG bound to real memory: why it was not deferred */
    struct tl_mem *mem;
    VkImageLayout lay;     /* the layout DXVK last asked for (barriers left out) */
    VkImageLayout lay_now; /* the image's layout on the GPU (S_MADE) */
    int content;           /* something was written into it on the GPU */
    int standin;
    tl_op *ops;
    uint32_t nops, capops, pending;
    struct tl_view *views;
    double t_wait;
    struct tl_img *next;
} tl_img;
enum { S_ELIG, S_WAIT, S_MADE };

typedef struct tl_mem {
    VkDeviceMemory fake, real;
    uint64_t size;
    uint32_t type;
    int have_prio, have_flags;
    float prio;
    VkMemoryAllocateFlagsInfo flags;
    tl_img *img;
    struct tl_mem *next;
} tl_mem;

typedef struct tl_view {
    VkImageView fake, real, stand;
    VkImageViewCreateInfo ci;
    int have_usage, have_minlod;
    VkImageViewUsageCreateInfo usage;
    VkImageViewMinLodCreateInfoEXT minlod;
    tl_img *img;
    struct tl_view *next;      /* bucket chain */
    struct tl_view *inext;     /* the image's views */
    VkImage st_img;
    VkDeviceMemory st_mem;
} tl_view;

typedef struct tl_cb {
    VkCommandBuffer cb;
    VkCommandPool pool;
    tl_img **imgs;          /* images with steps pending in it (may repeat) */
    uint32_t n, cap;
    struct tl_cb *next;
} tl_cb;

typedef struct tl_buf { VkBuffer b; VkDeviceMemory mem; VkDeviceSize off; struct tl_buf *next; } tl_buf;
typedef struct tl_tmpl { VkDescriptorUpdateTemplate t; uint32_t n; size_t end; VkDescriptorUpdateTemplateEntry *e; struct tl_tmpl *next; } tl_tmpl;
typedef struct tl_q { VkQueue q; uint32_t family; } tl_q;

typedef struct tl_dev {
    vkb_srv_table *t;
    pthread_mutex_t lock;
    int force, logging;
    double start, low_s, period, bg_gap;
    int failed;              /* a first use could not be made: no more textures wait */
    int disk_off;            /* the cache dir has too little room */
    uint64_t free_mb_test;
    tl_img *imgs[TL_BUCKETS];
    tl_mem *mems[TL_BUCKETS];
    tl_view *views[TL_BUCKETS];
    tl_cb *cbs[TL_BUCKETS];
    tl_buf *bufs[TL_BUCKETS];
    tl_tmpl *tmpls[256];
    tl_q qs[16];
    uint64_t pend_total;     /* steps kept in command buffers not submitted yet (pool resets scan only when some are) */
    uint32_t nq;
    uint64_t next_id;
    /* own upload command buffers: one pool per family */
    VkCommandPool pool[8];
    uint32_t pool_family[8], npools;
    VkFence fence;
    /* uploads in flight: submitted, not waited for (the app's later submits on the queue come after them); their staging freed once done */
    struct tl_slot { VkFence f; VkCommandBuffer cb; VkCommandPool pool; VkBuffer sb; VkDeviceMemory sm; int busy; double at; } slot[TL_SLOTS];
    uint64_t slot_waits;
    VkPhysicalDeviceMemoryProperties mp;
    /* file */
    int fd;
    char dir[600];
    uint64_t file_end, file_live, ram_live;
    tl_blob *qhead, *qtail;
    pthread_cond_t qcond;
    uint64_t written, write_ns, write_fail;
    int write_fail_test;
    /* stats */
    uint64_t n_wait, n_made_use, n_made_bg, n_standin, n_retry, upload_bytes, wait_bytes;
    double ms[TL_SAMPLES];
    uint32_t nms;
    double bg_first, bg_last, bg_gap_min;
    uint32_t bg_run;
    int fail_test;
    uint32_t told_create;
    double last_line;
    pthread_t bg_thread, wr_thread;
    int stop, threads;
    PFN_vkAllocateMemory alloc;
    PFN_vkBindImageMemory bind;
    PFN_vkBindImageMemory2 bind2;
    PFN_vkSetDeviceMemoryPriorityEXT prio;
    PFN_vkGetDeviceMemoryCommitment commit;
    PFN_vkCreateImage create_img;
    PFN_vkDestroyImage destroy_img;
    PFN_vkGetImageMemoryRequirements reqs;
    PFN_vkCreateImageView create_view;
    PFN_vkDestroyImageView destroy_view;
    PFN_vkCreateDescriptorUpdateTemplate create_tmpl;
    PFN_vkDestroyDescriptorUpdateTemplate destroy_tmpl;
    PFN_vkUpdateDescriptorSets upd;
    PFN_vkUpdateDescriptorSetWithTemplate upd_tmpl;
    PFN_vkCmdPushDescriptorSet push;
    PFN_vkCmdPushDescriptorSet2 push2;
    PFN_vkCmdPushDescriptorSetWithTemplate push_tmpl;
    PFN_vkCmdCopyBufferToImage cp_b2i;
    PFN_vkCmdCopyBufferToImage2 cp_b2i2;
    PFN_vkCmdCopyImage cp_i2i;
    PFN_vkCmdCopyImage2 cp_i2i2;
    PFN_vkCmdBlitImage blit;
    PFN_vkCmdBlitImage2 blit2;
    PFN_vkCmdResolveImage resolve;
    PFN_vkCmdResolveImage2 resolve2;
    PFN_vkCmdCopyImageToBuffer cp_i2b;
    PFN_vkCmdCopyImageToBuffer2 cp_i2b2;
    PFN_vkCmdClearColorImage clear;
    PFN_vkCmdPipelineBarrier barrier;
    PFN_vkCmdPipelineBarrier2 barrier2;
    PFN_vkCmdWaitEvents wait_ev;
    PFN_vkCmdWaitEvents2 wait_ev2;
    PFN_vkCmdExecuteCommands exec;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2;
    PFN_vkGetDeviceQueue get_q;
    PFN_vkGetDeviceQueue2 get_q2;
    PFN_vkAllocateCommandBuffers alloc_cb;
    PFN_vkFreeCommandBuffers free_cb;
    PFN_vkBeginCommandBuffer begin_cb;
    PFN_vkResetCommandBuffer reset_cb;
    PFN_vkResetCommandPool reset_pool;
    PFN_vkDestroyCommandPool destroy_pool;
    PFN_vkBindBufferMemory bind_buf;
    PFN_vkBindBufferMemory2 bind_buf2;
    PFN_vkDestroyBuffer destroy_buf;
    PFN_vkCreateBuffer create_buf;
    PFN_vkGetBufferMemoryRequirements buf_reqs;
} tl_dev;

static tl_dev *devs[4096];
static tl_dev *last_dev;
int vkb_texlazy_used; /* a device has it on: the memory code checks for stand-in memory (vkb_texlazy_mem_free) */

static double tl_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static tl_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    tl_dev *u = t && t->id < 4096 ? devs[t->id] : NULL;
    return u ? u : __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
}

static unsigned hk(uint64_t k)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (unsigned)(k % TL_BUCKETS);
}

#define IS_FAKE_MEM(m) (((uint64_t)(uintptr_t)(m) >> 48) == TL_TAG_MEM)
#define IS_FAKE_VIEW(v) (((uint64_t)(uintptr_t)(v) >> 48) == TL_TAG_VIEW)
#define MB(x) ((double)(x) / 1048576.0)

/* ------------------------------------------------------------------ formats: bytes per block and block size (colour formats only) */

static uint32_t fmt_block(VkFormat f, uint32_t *bw, uint32_t *bh)
{
    static const uint8_t astc[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    unsigned v = (unsigned)f;
    *bw = *bh = 1;
    if (v == 1) return 1;
    if (v >= 2 && v <= 8) return 2;
    if (v >= 9 && v <= 15) return 1;
    if (v >= 16 && v <= 22) return 2;
    if (v >= 23 && v <= 36) return 3;
    if (v >= 37 && v <= 69) return 4;
    if (v >= 70 && v <= 76) return 2;
    if (v >= 77 && v <= 83) return 4;
    if (v >= 84 && v <= 90) return 6;
    if (v >= 91 && v <= 97) return 8;
    if (v >= 98 && v <= 100) return 4;
    if (v >= 101 && v <= 103) return 8;
    if (v >= 104 && v <= 106) return 12;
    if (v >= 107 && v <= 109) return 16;
    if (v >= 110 && v <= 112) return 8;
    if (v >= 113 && v <= 115) return 16;
    if (v >= 116 && v <= 118) return 24;
    if (v >= 119 && v <= 121) return 32;
    if (v == 122 || v == 123) return 4;
    *bw = *bh = 4;
    if (v >= 131 && v <= 146) return (v <= 134 || v == 139 || v == 140) ? 8 : 16;
    if (v >= 147 && v <= 156) return (v <= 150 || v == 153 || v == 154) ? 8 : 16;
    if (v >= 157 && v <= 184) {
        *bw = astc[(v - 157) / 2][0], *bh = astc[(v - 157) / 2][1];
        return 16;
    }
    *bw = *bh = 1;
    return 0; /* depth/stencil, multi-planar, extension formats: not deferred */
}

/* bytes a region reads from its buffer, from its bufferOffset */
static uint64_t region_span(VkFormat f, const VkBufferImageCopy *r)
{
    uint32_t bw, bh, bpb = fmt_block(f, &bw, &bh);
    uint64_t rl = r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width;
    uint64_t ih = r->bufferImageHeight ? r->bufferImageHeight : r->imageExtent.height;
    uint64_t row = (rl + bw - 1) / bw * bpb, slice = (ih + bh - 1) / bh * row;
    uint64_t wb = (r->imageExtent.width + bw - 1) / bw, hb = (r->imageExtent.height + bh - 1) / bh;
    uint64_t slices = (uint64_t)r->imageSubresource.layerCount * (r->imageExtent.depth ? r->imageExtent.depth : 1);
    if (!bpb || !wb || !hb || !slices) return 0;
    return (slices - 1) * slice + (hb - 1) * row + wb * bpb;
}

/* ------------------------------------------------------------------ lookups (lock held) */

static tl_img *img_get(tl_dev *u, VkImage i)
{
    for (tl_img *m = u->imgs[hk((uint64_t)(uintptr_t)i)]; m; m = m->next)
        if (m->i == i) return m;
    return NULL;
}

static tl_mem *mem_get(tl_dev *u, VkDeviceMemory x)
{
    for (tl_mem *m = u->mems[hk((uint64_t)(uintptr_t)x)]; m; m = m->next)
        if (m->fake == x) return m;
    return NULL;
}

static tl_view *view_get(tl_dev *u, VkImageView v)
{
    for (tl_view *w = u->views[hk((uint64_t)(uintptr_t)v)]; w; w = w->next)
        if (w->fake == v) return w;
    return NULL;
}

static tl_cb *cb_get(tl_dev *u, VkCommandBuffer cb, int make)
{
    unsigned b = hk((uint64_t)(uintptr_t)cb);
    tl_cb *x = u->cbs[b];
    while (x && x->cb != cb) x = x->next;
    if (!x && make && (x = calloc(1, sizeof(*x))) != NULL) x->cb = cb, x->next = u->cbs[b], u->cbs[b] = x;
    return x;
}

static tl_buf *buf_get(tl_dev *u, VkBuffer b)
{
    for (tl_buf *x = u->bufs[hk((uint64_t)(uintptr_t)b)]; x; x = x->next)
        if (x->b == b) return x;
    return NULL;
}

/* ------------------------------------------------------------------ when */

static int mem_low_now(tl_dev *u)
{
    if (u->force) return 1;
    if (u->low_s > 0) return tl_now() - u->start < u->low_s;
    if (vkb_mem_low()) return 1;
    static double at;
    static int low;
    double now = tl_now();
    if (now - at > 0.25) {
        uint64_t total = vkb_memtotal_mb(), avail = vkb_memavail_kb() >> 10;
        low = total && avail && avail < total / 8;
        at = now;
    }
    return low;
}

static uint64_t free_mb(tl_dev *u)
{
    if (u->free_mb_test) return u->free_mb_test;
    struct statvfs sv;
    if (statvfs(u->dir, &sv)) return 0;
    return (uint64_t)sv.f_bavail * sv.f_frsize >> 20;
}

/* ------------------------------------------------------------------ the file */

static void blob_free(tl_dev *u, tl_blob *b)
{
    if (!b) return;
    if (b->queued) { /* the writer owns it: it lets go */
        b->dead = 1;
        return;
    }
    if (b->in_file) {
        fallocate(u->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)b->off, (off_t)b->len);
        u->file_live -= b->len;
    }
    if (b->ram) u->ram_live -= b->len;
    free(b->ram);
    free(b);
}

static void *wr_main(void *arg)
{
    tl_dev *u = arg;
    vkb_srv_set_current_table(u->t);
    pthread_mutex_lock(&u->lock);
    for (;;) {
        while (!u->qhead && !u->stop) pthread_cond_wait(&u->qcond, &u->lock);
        if (!u->qhead) break;
        tl_blob *b = u->qhead;
        u->qhead = b->qnext;
        if (!u->qhead) u->qtail = NULL;
        uint64_t off = u->file_end;
        /* read under the lock: dead is set by the app's threads (b->ram and len stay put while queued: only this thread frees them) */
        int dead = b->dead;
        const uint8_t *ram = b->ram;
        uint64_t len = b->len;
        if (!dead) u->file_end += (len + 4095) & ~4095ull;
        pthread_mutex_unlock(&u->lock);
        ssize_t w = -1;
        int e = 0;
        double t0 = tl_now();
        if (!dead) {
            if (u->write_fail_test || u->fd < 0) w = -1, e = u->fd < 0 ? EBADF : EIO;
            else {
                w = pwrite(u->fd, ram, (size_t)len, (off_t)off);
                e = errno;
                if (w == (ssize_t)len) sync_file_range(u->fd, (off_t)off, (off_t)len, SYNC_FILE_RANGE_WRITE);
            }
        }
        double dt = tl_now() - t0;
        pthread_mutex_lock(&u->lock);
        b->queued = 0;
        if (b->dead) { /* let go while it was written: its range punched out */
            if (w == (ssize_t)b->len) fallocate(u->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)b->len);
            b->in_file = 0;
            blob_free(u, b);
            continue;
        }
        if (w == (ssize_t)b->len) {
            b->off = off, b->in_file = 1;
            u->file_live += b->len, u->written += b->len, u->write_ns += (uint64_t)(dt * 1e9);
            free(b->ram), b->ram = NULL;
            u->ram_live -= b->len;
        } else if (u->write_fail++ == 0)
            VKB_WARN("texlazy: the file could not be written (%s); waiting textures' bytes are kept in RAM (correct, nothing saved)", strerror(e));
    }
    pthread_mutex_unlock(&u->lock);
    return NULL;
}

/* lock held: a submitted upload's bytes to the writer */
static void blob_queue(tl_dev *u, tl_blob *b)
{
    b->queued = 1;
    b->qnext = NULL;
    if (u->qtail) u->qtail->qnext = b;
    else u->qhead = b;
    u->qtail = b;
    pthread_cond_signal(&u->qcond);
}

/* lock held: the blob's bytes (RAM or the file) into dst */
static int blob_read(tl_dev *u, tl_blob *b, uint8_t *dst)
{
    if (b->ram) {
        memcpy(dst, b->ram, (size_t)b->len);
        return 0;
    }
    if (!b->in_file) return -1;
    return pread(u->fd, dst, (size_t)b->len, (off_t)b->off) == (ssize_t)b->len ? 0 : -1;
}

/* ------------------------------------------------------------------ making */

static void ms_note(tl_dev *u, double ms)
{
    u->ms[u->nms++ % TL_SAMPLES] = ms;
}

static VkCommandPool pool_for(tl_dev *u, uint32_t family)
{
    for (uint32_t i = 0; i < u->npools; i++)
        if (u->pool_family[i] == family) return u->pool[i];
    if (u->npools >= 8) return VK_NULL_HANDLE;
    VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                  VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    VkCommandPool p;
    if (vkb_texlazy_below(u->t)->vkCreateCommandPool(u->t->device, &ci, NULL, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    u->pool[u->npools] = p, u->pool_family[u->npools++] = family;
    return p;
}

static uint32_t family_of(tl_dev *u, VkQueue q)
{
    for (uint32_t i = 0; i < u->nq; i++)
        if (u->qs[i].q == q) return u->qs[i].family;
    return 0;
}

static uint32_t host_type(tl_dev *u, uint32_t bits)
{
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < u->mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (u->mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

/* lock held: uploads in flight that are done give back their staging and command buffer; all = wait for every one */
static void slots_reap(tl_dev *u, int all)
{
    const vkb_dispatch *b = vkb_texlazy_below(u->t);
    VkDevice d = u->t->device;
    for (int i = 0; i < TL_SLOTS; i++) {
        struct tl_slot *x = &u->slot[i];
        if (!x->busy) continue;
        if (b->vkWaitForFences(d, 1, &x->f, VK_TRUE, all ? 10000000000ull : 0) != VK_SUCCESS) continue;
        b->vkFreeCommandBuffers(d, x->pool, 1, &x->cb);
        if (x->sb) b->vkDestroyBuffer(d, x->sb, NULL);
        if (x->sm) u->t->real.vkFreeMemory(d, x->sm, NULL);
        x->busy = 0;
    }
}

/* lock held: a free slot (the oldest waited for when all are in flight), -1: none */
static int slot_get(tl_dev *u)
{
    const vkb_dispatch *b = vkb_texlazy_below(u->t);
    slots_reap(u, 0);
    int old = -1;
    for (int i = 0; i < TL_SLOTS; i++) {
        if (!u->slot[i].f) {
            VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0};
            if (b->vkCreateFence(u->t->device, &fci, NULL, &u->slot[i].f) != VK_SUCCESS) continue;
        }
        if (!u->slot[i].busy) return i;
        if (old < 0 || u->slot[i].at < u->slot[old].at) old = i;
    }
    if (old < 0) return -1;
    u->slot_waits++;
    b->vkWaitForFences(u->t->device, 1, &u->slot[old].f, VK_TRUE, 10000000000ull);
    slots_reap(u, 0);
    return u->slot[old].busy ? -1 : old;
}

/* lock held: replays ops [from, to) of images imgs[] (their submitted steps, from) into the images on queue q, waited for.
 * Each image: its layout to TRANSFER_DST (from what it holds, or UNDEFINED), the steps in order, then the layout DXVK last asked for. */
static int upload_now(tl_dev *u, VkQueue q, tl_img **imgs, uint32_t n, int pending_only_cb, VkCommandBuffer from_cb)
{
    const vkb_dispatch *b = vkb_texlazy_below(u->t);
    VkDevice d = u->t->device;
    /* the staging: every blob of every step that goes */
    uint64_t total = 0;
    for (uint32_t k = 0; k < n; k++)
        for (uint32_t s = 0; s < imgs[k]->nops; s++) {
            tl_op *o = &imgs[k]->ops[s];
            if (o->blob && (pending_only_cb ? o->cb == from_cb : !o->cb)) total += (o->blob->len + 15) & ~15ull;
        }
    VkBuffer sb = VK_NULL_HANDLE;
    VkDeviceMemory sm = VK_NULL_HANDLE;
    uint8_t *sp = NULL;
    int rc = -1;
    if (total) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
        if (b->vkCreateBuffer(d, &bci, NULL, &sb) != VK_SUCCESS) return -1;
        VkMemoryRequirements mr;
        b->vkGetBufferMemoryRequirements(d, sb, &mr);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, host_type(u, mr.memoryTypeBits)};
        if (ai.memoryTypeIndex == UINT32_MAX || b->vkAllocateMemory(d, &ai, NULL, &sm) != VK_SUCCESS) goto out;
        if (b->vkBindBufferMemory(d, sb, sm, 0) != VK_SUCCESS || u->t->real.vkMapMemory(d, sm, 0, VK_WHOLE_SIZE, 0, (void **)&sp) != VK_SUCCESS) goto out;
    }
    VkCommandPool pool = pool_for(u, family_of(u, q));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    if (!pool || b->vkAllocateCommandBuffers(d, &cai, &cb) != VK_SUCCESS) goto out;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
    b->vkBeginCommandBuffer(cb, &bi);
    uint64_t at = 0, bytes = 0;
    uint32_t recorded = 0;
    for (uint32_t k = 0; k < n; k++) {
        tl_img *m = imgs[k];
        int any = 0;
        for (uint32_t s = 0; s < m->nops; s++) any |= pending_only_cb ? m->ops[s].cb == from_cb : !m->ops[s].cb;
        VkImageLayout to = m->lay != VK_IMAGE_LAYOUT_UNDEFINED ? m->lay : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                   m->content ? m->lay_now : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, m->i,
                                   {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
        if (!any) { /* nothing to write: only the layout DXVK believes it has */
            if (m->lay == VK_IMAGE_LAYOUT_UNDEFINED || m->lay_now == m->lay) continue;
            ib.oldLayout = m->content ? m->lay_now : VK_IMAGE_LAYOUT_UNDEFINED, ib.newLayout = m->lay;
            ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
            b->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
            m->lay_now = m->lay;
            recorded++;
            continue;
        }
        recorded++;
        b->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        for (uint32_t s = 0; s < m->nops; s++) {
            tl_op *o = &m->ops[s];
            if (pending_only_cb ? o->cb != from_cb : o->cb != VK_NULL_HANDLE) continue;
            if (o->kind == OP_CLEAR) {
                b->vkCmdClearColorImage(cb, m->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &o->clear, o->n, o->rg);
                continue;
            }
            if (!o->blob || blob_read(u, o->blob, sp + at)) {
                VKB_WARN("texlazy: an upload's bytes could not be read back (%s); that part of a %ux%u texture stays undefined",
                         o->blob ? strerror(errno) : "none kept", m->w, m->h);
                continue;
            }
            VkBufferImageCopy rr[64];
            for (uint32_t r = 0; r < o->n; r += 64) {
                uint32_t c = o->n - r < 64 ? o->n - r : 64;
                for (uint32_t j = 0; j < c; j++) rr[j] = o->r[r + j], rr[j].bufferOffset += at;
                b->vkCmdCopyBufferToImage(cb, sb, m->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, c, rr);
            }
            at += (o->blob->len + 15) & ~15ull;
            bytes += o->blob->len;
        }
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ib.newLayout = to;
        b->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        m->lay_now = to, m->content = 1;
    }
    b->vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    VkResult r = VK_SUCCESS;
    int sl = recorded ? slot_get(u) : -1;
    if (sl >= 0) { /* not waited for: whatever the app submits to this queue later runs after it (the last barrier covers it) */
        struct tl_slot *x = &u->slot[sl];
        b->vkResetFences(d, 1, &x->f);
        if (sp) u->t->real.vkUnmapMemory(d, sm), sp = NULL;
        r = u->submit(q, 1, &si, x->f);
        if (r == VK_SUCCESS) {
            x->cb = cb, x->pool = pool, x->sb = sb, x->sm = sm, x->busy = 1, x->at = tl_now();
            sb = VK_NULL_HANDLE, sm = VK_NULL_HANDLE, cb = VK_NULL_HANDLE;
        }
    } else if (recorded) { /* no slot: waited for */
        b->vkResetFences(d, 1, &u->fence);
        r = u->submit(q, 1, &si, u->fence);
        if (r == VK_SUCCESS) r = b->vkWaitForFences(d, 1, &u->fence, VK_TRUE, 10000000000ull);
    }
    if (cb) b->vkFreeCommandBuffers(d, pool, 1, &cb);
    u->upload_bytes += bytes;
    rc = r == VK_SUCCESS ? 0 : -1;
    if (rc) VKB_WARN("texlazy: an upload at first use failed: %d", r);
    /* the steps that went: their bytes are no longer needed */
    for (uint32_t k = 0; k < n; k++) {
        tl_img *m = imgs[k];
        uint32_t keep = 0;
        for (uint32_t s = 0; s < m->nops; s++) {
            tl_op *o = &m->ops[s];
            if (pending_only_cb ? o->cb == from_cb : !o->cb) {
                blob_free(u, o->blob);
                free(o->r), free(o->rg);
                if (o->cb) m->pending--, u->pend_total--;
            } else
                m->ops[keep++] = *o;
        }
        m->nops = keep;
    }
out:
    if (sp) u->t->real.vkUnmapMemory(d, sm);
    if (sb) b->vkDestroyBuffer(d, sb, NULL);
    if (sm) u->t->real.vkFreeMemory(d, sm, NULL);
    return rc;
}

/* the queue our own uploads go to outside a submit: the first the app took */
static VkQueue main_queue(tl_dev *u)
{
    return u->nq ? u->qs[0].q : VK_NULL_HANDLE;
}

static void op_free_all(tl_dev *u, tl_img *m)
{
    u->pend_total -= m->pending;
    for (uint32_t s = 0; s < m->nops; s++) {
        blob_free(u, m->ops[s].blob);
        free(m->ops[s].r), free(m->ops[s].rg);
    }
    free(m->ops);
    m->ops = NULL, m->nops = m->capops = m->pending = 0;
}

/* lock held: a 4x4 image of zeros standing in for one that could not be made (its views' formats and types) */
static void standin(tl_dev *u, tl_img *m)
{
    const vkb_dispatch *b = vkb_texlazy_below(u->t);
    VkDevice d = u->t->device;
    for (tl_view *v = m->views; v; v = v->inext) {
        if (v->stand) continue;
        uint32_t layers = v->ci.subresourceRange.layerCount == VK_REMAINING_ARRAY_LAYERS ? m->layers - v->ci.subresourceRange.baseArrayLayer
                                                                                          : v->ci.subresourceRange.layerCount;
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, m->flags & (VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT | VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT),
                                VK_IMAGE_TYPE_2D, m->fmt, {4, 4, 1}, 1, layers ? layers : 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED};
        VkMemoryRequirements mr;
        if (u->create_img(d, &ci, NULL, &v->st_img) != VK_SUCCESS) continue;
        u->reqs(d, v->st_img, &mr);
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < u->mp.memoryTypeCount && type == UINT32_MAX; i++)
            if (mr.memoryTypeBits & (1u << i)) type = i;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, type};
        if (u->alloc(d, &ai, NULL, &v->st_mem) != VK_SUCCESS || u->bind(d, v->st_img, v->st_mem, 0) != VK_SUCCESS) continue;
        VkImageViewCreateInfo vi = v->ci;
        vi.image = v->st_img, vi.subresourceRange.baseMipLevel = 0, vi.subresourceRange.levelCount = 1, vi.subresourceRange.baseArrayLayer = 0;
        vi.subresourceRange.layerCount = layers ? layers : 1;
        vi.pNext = NULL;
        if (u->create_view(d, &vi, NULL, &v->stand) != VK_SUCCESS) continue;
        /* zeros, in the layout the app's descriptors say (DXVK: shader read only or general) */
        VkQueue q = main_queue(u);
        VkCommandPool pool = pool_for(u, family_of(u, q));
        VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkCommandBuffer cb;
        if (!q || !pool || b->vkAllocateCommandBuffers(d, &cai, &cb) != VK_SUCCESS) continue;
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL};
        b->vkBeginCommandBuffer(cb, &bi);
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
        VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, v->st_img, all};
        b->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        VkClearColorValue z = {.uint32 = {0, 0, 0, 0}};
        if (fmt_block(m->fmt, &(uint32_t){0}, &(uint32_t){0}) && !(m->fmt >= 131 && m->fmt <= 184)) b->vkCmdClearColorImage(cb, v->st_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &all);
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.newLayout = m->lay == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
        b->vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
        b->vkResetFences(d, 1, &u->fence);
        if (u->submit(q, 1, &si, u->fence) == VK_SUCCESS) b->vkWaitForFences(d, 1, &u->fence, VK_TRUE, 10000000000ull);
        b->vkFreeCommandBuffers(d, pool, 1, &cb);
    }
}

/* lock held: the image gets its memory, bind, views and submitted steps now. bg: from the background maker. 0 = made */
static int make(tl_dev *u, tl_img *m, int bg)
{
    if (m->state != S_WAIT) return 0;
    double t0 = tl_now();
    VkDevice d = u->t->device;
    tl_mem *mm = m->mem;
    if (!mm) { /* its memory was freed while it waited: nothing to bind (a use of it is the app's error) */
        m->state = S_MADE;
        return -1;
    }
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, m->i, VK_NULL_HANDLE};
    VkMemoryPriorityAllocateInfoEXT pr = {VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT, NULL, mm->prio};
    VkMemoryAllocateFlagsInfo fl = mm->flags;
    const void *chain = &ded;
    if (mm->have_prio) pr.pNext = chain, chain = &pr;
    if (mm->have_flags) fl.pNext = chain, chain = &fl;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, chain, mm->size, mm->type};
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkResult first = VK_SUCCESS;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (u->fail_test > 0) {
            u->fail_test--;
            r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        } else
            r = u->alloc(d, &ai, NULL, &mm->real);
        if (r == VK_SUCCESS) {
            if (attempt) {
                u->n_retry++;
                VKB_WARN("texlazy: the allocation for a %ux%u texture (%.1f MB) at its first use failed once (%d); made on the retry", m->w, m->h,
                         MB(mm->size), first);
            }
            break;
        }
        mm->real = VK_NULL_HANDLE;
        first = r;
    }
    if (r == VK_SUCCESS && u->bind(d, m->i, mm->real, 0) != VK_SUCCESS) {
        u->t->real.vkFreeMemory(d, mm->real, NULL);
        mm->real = VK_NULL_HANDLE;
        r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (r != VK_SUCCESS) {
        standin(u, m);
        u->n_standin++;
        m->standin = 1, m->state = S_MADE;
        op_free_all(u, m);
        u->wait_bytes -= m->bytes;
        if (!u->failed)
            VKB_WARN("texlazy: a %ux%u texture could not be made at its first use; its views show a 4x4 stand-in of zeros; no more "
                     "textures wait on device %u", m->w, m->h, u->t->id);
        u->failed = 1;
        return -1;
    }
    for (tl_view *v = m->views; v; v = v->inext) {
        VkImageViewCreateInfo vi = v->ci;
        const void *vc = NULL;
        if (v->have_minlod) v->minlod.pNext = vc, vc = &v->minlod;
        if (v->have_usage) v->usage.pNext = vc, vc = &v->usage;
        vi.pNext = vc;
        if (u->create_view(d, &vi, NULL, &v->real) != VK_SUCCESS)
            VKB_WARN("texlazy: a view of a %ux%u texture could not be made at its first use", m->w, m->h);
    }
    m->state = S_MADE;
    u->wait_bytes -= m->bytes;
    VkQueue q = main_queue(u);
    tl_img *one[1] = {m};
    if (q) upload_now(u, q, one, 1, 0, VK_NULL_HANDLE);
    double ms = (tl_now() - t0) * 1e3;
    ms_note(u, ms);
    if (bg) {
        double now = tl_now();
        if (!u->bg_run) u->bg_first = now, u->bg_gap_min = 1e9;
        else if (now - u->bg_last < u->bg_gap_min) u->bg_gap_min = now - u->bg_last;
        u->bg_last = now, u->bg_run++;
        u->n_made_bg++;
    } else
        u->n_made_use++;
    return 0;
}

/* lock held: the real view of a stand-in view (made first if its image waits); NULL when unknown */
static VkImageView real_view(tl_dev *u, VkImageView v)
{
    tl_view *w = view_get(u, v);
    if (!w) return VK_NULL_HANDLE;
    if (w->img && w->img->state == S_WAIT) make(u, w->img, 0);
    if (w->real) return w->real;
    if (!w->stand && w->img && w->img->standin) standin(u, w->img);
    return w->stand;
}

/* lock held: a first use of image i (anything but a kept upload) */
static void use_img(tl_dev *u, VkImage i)
{
    tl_img *m = i ? img_get(u, i) : NULL;
    if (m && m->state == S_WAIT) make(u, m, 0);
}

/* ------------------------------------------------------------------ memory */

static const char *alloc_refuse(tl_dev *u, const VkMemoryAllocateInfo *ai, tl_img **img, int *have_prio, float *prio, VkMemoryAllocateFlagsInfo *fl,
                                int *have_fl)
{
    const VkMemoryDedicatedAllocateInfo *ded = NULL;
    for (const VkBaseInStructure *b = ai->pNext; b; b = b->pNext)
        switch (b->sType) {
        case VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO: ded = (const void *)b; break;
        case VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT: *have_prio = 1, *prio = ((const VkMemoryPriorityAllocateInfoEXT *)b)->priority; break;
        case VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO: *have_fl = 1, *fl = *(const VkMemoryAllocateFlagsInfo *)b, fl->pNext = NULL; break;
        default: return "allocation chain";
        }
    if (!ded || !ded->image || ded->buffer) return NULL;
    *img = img_get(u, ded->image);
    if (!*img || (*img)->state != S_ELIG) return NULL;
    if (u->failed) return "a first use failed earlier";
    if (u->disk_off) return "cache dir full";
    if (!mem_low_now(u)) return "memory not low";
    return "";
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *out)
{
    tl_dev *u = cur();
    tl_img *m = NULL;
    int hp = 0, hf = 0;
    float prio = 0.5f;
    VkMemoryAllocateFlagsInfo fl = {0};
    pthread_mutex_lock(&u->lock);
    const char *why = ai ? alloc_refuse(u, ai, &m, &hp, &prio, &fl, &hf) : NULL;
    if (why && !*why) {
        tl_mem *mm = calloc(1, sizeof(*mm));
        if (mm) {
            mm->fake = (VkDeviceMemory)(uintptr_t)((TL_TAG_MEM << 48) | (++u->next_id << 4));
            mm->size = ai->allocationSize, mm->type = ai->memoryTypeIndex, mm->img = m;
            mm->have_prio = hp, mm->prio = prio, mm->have_flags = hf, mm->flags = fl;
            unsigned b = hk((uint64_t)(uintptr_t)mm->fake);
            mm->next = u->mems[b], u->mems[b] = mm;
            *out = mm->fake;
            pthread_mutex_unlock(&u->lock);
            return VK_SUCCESS;
        }
    }
    if (m && why) m->why = why;
    pthread_mutex_unlock(&u->lock);
    return u->alloc(d, ai, a, out);
}

/* the memory code's vkb_mem_release / vkb_mem_free_all, for stand-in memory: 1 = it was ours (the driver never saw it) */
int vkb_texlazy_mem_free(vkb_srv_table *t, VkDeviceMemory mem)
{
    if (!IS_FAKE_MEM(mem)) return 0;
    tl_dev *u = t && t->id < 4096 ? devs[t->id] : NULL;
    if (!u) return 1; /* its device's layer is gone: it freed what it made */
    pthread_mutex_lock(&u->lock);
    tl_mem **pp = &u->mems[hk((uint64_t)(uintptr_t)mem)];
    while (*pp && (*pp)->fake != mem) pp = &(*pp)->next;
    tl_mem *mm = *pp;
    if (mm) {
        *pp = mm->next;
        if (mm->img) {
            if (mm->img->state == S_WAIT) u->wait_bytes -= mm->img->bytes, mm->img->state = S_MADE;
            mm->img->mem = NULL;
        }
        if (mm->real) t->real.vkFreeMemory(t->device, mm->real, NULL);
        free(mm);
    }
    pthread_mutex_unlock(&u->lock);
    return 1;
}

static VKAPI_ATTR void VKAPI_CALL tl_GetDeviceMemoryCommitment(VkDevice d, VkDeviceMemory mem, VkDeviceSize *out)
{
    tl_dev *u = cur();
    if (IS_FAKE_MEM(mem)) {
        pthread_mutex_lock(&u->lock);
        tl_mem *mm = mem_get(u, mem);
        VkDeviceMemory real = mm ? mm->real : VK_NULL_HANDLE;
        pthread_mutex_unlock(&u->lock);
        if (!real) {
            if (out) *out = 0;
            return;
        }
        mem = real;
    }
    u->commit(d, mem, out);
}

static VKAPI_ATTR void VKAPI_CALL tl_SetDeviceMemoryPriorityEXT(VkDevice d, VkDeviceMemory mem, float p)
{
    tl_dev *u = cur();
    if (IS_FAKE_MEM(mem)) {
        pthread_mutex_lock(&u->lock);
        tl_mem *mm = mem_get(u, mem);
        if (mm) mm->have_prio = 1, mm->prio = p;
        VkDeviceMemory real = mm ? mm->real : VK_NULL_HANDLE;
        pthread_mutex_unlock(&u->lock);
        if (!real) return;
        mem = real;
    }
    u->prio(d, mem, p);
}

/* lock held: image i bound to mem: 1 when it now waits (the bind goes nowhere) */
static int bound(tl_dev *u, VkImage i, VkDeviceMemory mem)
{
    tl_img *m = img_get(u, i);
    if (!m || m->state != S_ELIG) return 0;
    tl_mem *mm = IS_FAKE_MEM(mem) ? mem_get(u, mem) : NULL;
    if (mm && mm->img == m) {
        m->state = S_WAIT, m->mem = mm, m->t_wait = tl_now();
        u->n_wait++, u->wait_bytes += m->bytes;
        if (u->logging) VKB_INFO("texlazy: image %ux%u fmt %d, %llu KB: waits", m->w, m->h, (int)m->fmt, (unsigned long long)(m->bytes >> 10));
        return 1;
    }
    if (u->logging) VKB_INFO("texlazy: image %ux%u fmt %d, %llu KB: made at once (%s)", m->w, m->h, (int)m->fmt, (unsigned long long)(m->bytes >> 10),
                             m->why ? m->why : "memory not its own");
    /* not ours to follow any more */
    tl_img **pp = &u->imgs[hk((uint64_t)(uintptr_t)i)];
    while (*pp && *pp != m) pp = &(*pp)->next;
    if (*pp) *pp = m->next;
    free(m);
    return 0;
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_BindImageMemory(VkDevice d, VkImage i, VkDeviceMemory mem, VkDeviceSize off)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    int waits = bound(u, i, mem);
    pthread_mutex_unlock(&u->lock);
    if (waits) return VK_SUCCESS;
    if (IS_FAKE_MEM(mem)) return VK_ERROR_UNKNOWN; /* our memory bound to another image: the app's error */
    return u->bind(d, i, mem, off);
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *bi)
{
    tl_dev *u = cur();
    int any = 0;
    for (uint32_t k = 0; k < n; k++) any |= IS_FAKE_MEM(bi[k].memory);
    pthread_mutex_lock(&u->lock);
    if (!any) {
        for (uint32_t k = 0; k < n; k++) bound(u, bi[k].image, bi[k].memory);
        pthread_mutex_unlock(&u->lock);
        return u->bind2(d, n, bi);
    }
    VkBindImageMemoryInfo *rest = malloc((n ? n : 1) * sizeof(*rest));
    uint32_t nr = 0;
    for (uint32_t k = 0; k < n; k++) {
        int waits = 0;
        if (IS_FAKE_MEM(bi[k].memory)) {
            for (const VkBaseInStructure *s = bi[k].pNext; s; s = s->pNext)
                if (s->sType == VK_STRUCTURE_TYPE_BIND_MEMORY_STATUS) *((const VkBindMemoryStatus *)s)->pResult = VK_SUCCESS;
            waits = bound(u, bi[k].image, bi[k].memory);
        } else
            bound(u, bi[k].image, bi[k].memory);
        if (!waits && rest) rest[nr++] = bi[k];
    }
    pthread_mutex_unlock(&u->lock);
    VkResult r = nr ? u->bind2(d, nr, rest) : VK_SUCCESS;
    free(rest);
    return r;
}

/* ------------------------------------------------------------------ images and views */

static const char *create_refuse(const VkImageCreateInfo *ci, uint64_t bytes)
{
    const VkImageUsageFlags rw = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                 VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    const VkImageCreateFlags no = VK_IMAGE_CREATE_ALIAS_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                                  VK_IMAGE_CREATE_SPARSE_ALIASED_BIT | VK_IMAGE_CREATE_DISJOINT_BIT | VK_IMAGE_CREATE_PROTECTED_BIT;
    uint32_t bw, bh;
    if (!(ci->usage & VK_IMAGE_USAGE_SAMPLED_BIT) || (ci->usage & rw)) return "target or storage";
    if (ci->flags & no) return "alias, sparse or disjoint";
    if (ci->tiling != VK_IMAGE_TILING_OPTIMAL) return "linear or modifier tiling"; /* (the client adds external memory to linear ones) */
    for (const VkBaseInStructure *q = ci->pNext; q; q = q->pNext)
        if (q->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) return "external memory";
    if (ci->imageType != VK_IMAGE_TYPE_2D) return "not 2D";
    if (ci->samples != VK_SAMPLE_COUNT_1_BIT) return "multisampled";
    if (!fmt_block(ci->format, &bw, &bh)) return "format";
    if (bytes < TL_MIN_BYTES) return "small";
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    tl_dev *u = cur();
    /* the app's create info as it came: the BC emulation beneath rewrites the one it is handed (format, usage) */
    VkImageCreateInfo app = ci ? *ci : (VkImageCreateInfo){0};
    VkResult r = u->create_img(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    ci = &app;
    VkMemoryRequirements mr = {0};
    u->reqs(d, *out, &mr);
    const char *why = create_refuse(ci, mr.size);
    if (why) {
        if (u->logging && __atomic_fetch_add(&u->told_create, 1, __ATOMIC_RELAXED) < 500)
            VKB_INFO("texlazy: image %ux%u fmt %d, %llu KB: made at once (%s)", ci->extent.width, ci->extent.height, (int)ci->format,
                     (unsigned long long)(mr.size >> 10), why);
        return r;
    }
    tl_img *m = calloc(1, sizeof(*m));
    if (!m) return r;
    m->i = *out, m->bytes = mr.size, m->fmt = ci->format, m->w = ci->extent.width, m->h = ci->extent.height, m->mips = ci->mipLevels;
    m->layers = ci->arrayLayers, m->flags = ci->flags, m->state = S_ELIG;
    pthread_mutex_lock(&u->lock);
    unsigned b = hk((uint64_t)(uintptr_t)*out);
    m->next = u->imgs[b], u->imgs[b] = m;
    pthread_mutex_unlock(&u->lock);
    return r;
}

static void view_unlink(tl_dev *u, tl_view *w)
{
    tl_view **pp = &u->views[hk((uint64_t)(uintptr_t)w->fake)];
    while (*pp && *pp != w) pp = &(*pp)->next;
    if (*pp) *pp = w->next;
    if (w->img) {
        tl_view **ip = &w->img->views;
        while (*ip && *ip != w) ip = &(*ip)->inext;
        if (*ip) *ip = w->inext;
    }
}

static void view_free(tl_dev *u, tl_view *w)
{
    VkDevice d = u->t->device;
    if (w->real) u->destroy_view(d, w->real, NULL);
    if (w->stand) u->destroy_view(d, w->stand, NULL);
    if (w->st_img) u->destroy_img(d, w->st_img, NULL);
    if (w->st_mem) u->t->real.vkFreeMemory(d, w->st_mem, NULL);
    free(w);
}

static VKAPI_ATTR void VKAPI_CALL tl_DestroyImage(VkDevice d, VkImage x, const VkAllocationCallbacks *a)
{
    tl_dev *u = cur();
    if (x) {
        pthread_mutex_lock(&u->lock);
        tl_img **pp = &u->imgs[hk((uint64_t)(uintptr_t)x)];
        while (*pp && (*pp)->i != x) pp = &(*pp)->next;
        tl_img *m = *pp;
        if (m) {
            *pp = m->next;
            if (m->state == S_WAIT) u->wait_bytes -= m->bytes;
            op_free_all(u, m);
            if (m->mem) m->mem->img = NULL;
            for (tl_view *w = m->views; w; w = w->inext) w->img = NULL; /* views left alive: the app's error; they keep their handles */
            /* steps pending in command buffers: those lists hold m; drop it from them */
            for (unsigned k = 0; m->pending && k < TL_BUCKETS; k++)
                for (tl_cb *c = u->cbs[k]; c; c = c->next)
                    for (uint32_t j = 0; j < c->n; j++)
                        if (c->imgs[j] == m) c->imgs[j] = NULL;
            free(m);
        }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_img(d, x, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    tl_dev *u = cur();
    if (ci && out) {
        pthread_mutex_lock(&u->lock);
        tl_img *m = img_get(u, ci->image);
        if (m && m->state == S_WAIT) {
            int ok = 1;
            tl_view *w = calloc(1, sizeof(*w));
            for (const VkBaseInStructure *q = ci->pNext; w && q; q = q->pNext)
                if (q->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO) w->have_usage = 1, w->usage = *(const VkImageViewUsageCreateInfo *)q;
                else if (q->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_MIN_LOD_CREATE_INFO_EXT) w->have_minlod = 1, w->minlod = *(const VkImageViewMinLodCreateInfoEXT *)q;
                else ok = 0;
            if (w && ok) {
                w->ci = *ci, w->ci.pNext = NULL, w->img = m;
                w->fake = (VkImageView)(uintptr_t)((TL_TAG_VIEW << 48) | (++u->next_id << 4));
                unsigned b = hk((uint64_t)(uintptr_t)w->fake);
                w->next = u->views[b], u->views[b] = w;
                w->inext = m->views, m->views = w;
                *out = w->fake;
                pthread_mutex_unlock(&u->lock);
                return VK_SUCCESS;
            }
            free(w);
            make(u, m, 0); /* a view chain we do not keep: made now */
        }
        pthread_mutex_unlock(&u->lock);
    }
    return u->create_view(d, ci, a, out);
}

static VKAPI_ATTR void VKAPI_CALL tl_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{
    tl_dev *u = cur();
    if (IS_FAKE_VIEW(v)) {
        pthread_mutex_lock(&u->lock);
        tl_view *w = view_get(u, v);
        if (w) view_unlink(u, w), view_free(u, w);
        pthread_mutex_unlock(&u->lock);
        return;
    }
    u->destroy_view(d, v, a);
}

/* ------------------------------------------------------------------ descriptors: stand-in views swapped for real ones */

static int image_type(VkDescriptorType t)
{
    return t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
           t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

static int writes_fake(uint32_t n, const VkWriteDescriptorSet *w)
{
    for (uint32_t i = 0; w && i < n; i++)
        if (image_type(w[i].descriptorType) && w[i].pImageInfo)
            for (uint32_t k = 0; k < w[i].descriptorCount; k++)
                if (IS_FAKE_VIEW(w[i].pImageInfo[k].imageView)) return 1;
    return 0;
}

/* lock held: a copy of the writes with real views (*infos: the image infos to free) */
static VkWriteDescriptorSet *writes_real(tl_dev *u, uint32_t n, const VkWriteDescriptorSet *w, VkDescriptorImageInfo **infos)
{
    size_t ni = 0;
    for (uint32_t i = 0; i < n; i++)
        if (image_type(w[i].descriptorType) && w[i].pImageInfo) ni += w[i].descriptorCount;
    VkWriteDescriptorSet *c = malloc(n * sizeof(*c));
    VkDescriptorImageInfo *ii = malloc((ni ? ni : 1) * sizeof(*ii));
    if (!c || !ii) {
        free(c), free(ii);
        return NULL;
    }
    memcpy(c, w, n * sizeof(*c));
    size_t at = 0;
    for (uint32_t i = 0; i < n; i++)
        if (image_type(w[i].descriptorType) && w[i].pImageInfo) {
            for (uint32_t k = 0; k < w[i].descriptorCount; k++) {
                ii[at + k] = w[i].pImageInfo[k];
                if (IS_FAKE_VIEW(ii[at + k].imageView)) ii[at + k].imageView = real_view(u, ii[at + k].imageView);
            }
            c[i].pImageInfo = ii + at;
            at += w[i].descriptorCount;
        }
    *infos = ii;
    return c;
}

static VKAPI_ATTR void VKAPI_CALL tl_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *cp)
{
    tl_dev *u = cur();
    if (!writes_fake(nw, w)) {
        u->upd(d, nw, w, nc, cp);
        return;
    }
    VkDescriptorImageInfo *ii = NULL;
    pthread_mutex_lock(&u->lock);
    VkWriteDescriptorSet *c = writes_real(u, nw, w, &ii);
    pthread_mutex_unlock(&u->lock);
    u->upd(d, nw, c ? c : w, nc, cp);
    free(c), free(ii);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n,
                                                          const VkWriteDescriptorSet *w)
{
    tl_dev *u = cur();
    if (!writes_fake(n, w)) {
        u->push(cb, bp, l, set, n, w);
        return;
    }
    VkDescriptorImageInfo *ii = NULL;
    pthread_mutex_lock(&u->lock);
    VkWriteDescriptorSet *c = writes_real(u, n, w, &ii);
    pthread_mutex_unlock(&u->lock);
    u->push(cb, bp, l, set, n, c ? c : w);
    free(c), free(ii);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdPushDescriptorSet2(VkCommandBuffer cb, const VkPushDescriptorSetInfo *pi)
{
    tl_dev *u = cur();
    if (!pi || !writes_fake(pi->descriptorWriteCount, pi->pDescriptorWrites)) {
        u->push2(cb, pi);
        return;
    }
    VkDescriptorImageInfo *ii = NULL;
    pthread_mutex_lock(&u->lock);
    VkWriteDescriptorSet *c = writes_real(u, pi->descriptorWriteCount, pi->pDescriptorWrites, &ii);
    pthread_mutex_unlock(&u->lock);
    VkPushDescriptorSetInfo p = *pi;
    if (c) p.pDescriptorWrites = c;
    u->push2(cb, &p);
    free(c), free(ii);
}

static size_t entry_size(VkDescriptorType t, uint32_t count)
{
    switch (t) {
    case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: return count;
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: return sizeof(VkBufferView);
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: return sizeof(VkDescriptorBufferInfo);
    case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: return sizeof(uint64_t);
    default: return sizeof(VkDescriptorImageInfo);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_CreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                        const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
    tl_dev *u = cur();
    VkResult r = u->create_tmpl(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    tl_tmpl *p = calloc(1, sizeof(*p));
    if (!p || !(p->e = malloc((ci->descriptorUpdateEntryCount ? ci->descriptorUpdateEntryCount : 1) * sizeof(*p->e)))) {
        free(p);
        return r;
    }
    p->t = *out;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &ci->pDescriptorUpdateEntries[i];
        size_t end = e->descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK
                         ? e->offset + e->descriptorCount
                         : e->descriptorCount ? e->offset + (size_t)(e->descriptorCount - 1) * e->stride + entry_size(e->descriptorType, 1) : 0;
        if (end > p->end) p->end = end;
        if (image_type(e->descriptorType)) p->e[p->n++] = *e;
    }
    pthread_mutex_lock(&u->lock);
    unsigned b = hk((uint64_t)(uintptr_t)*out) & 255;
    p->next = u->tmpls[b], u->tmpls[b] = p;
    pthread_mutex_unlock(&u->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tl_DestroyDescriptorUpdateTemplate(VkDevice d, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks *a)
{
    tl_dev *u = cur();
    if (t) {
        pthread_mutex_lock(&u->lock);
        tl_tmpl **pp = &u->tmpls[hk((uint64_t)(uintptr_t)t) & 255];
        while (*pp && (*pp)->t != t) pp = &(*pp)->next;
        if (*pp) {
            tl_tmpl *p = *pp;
            *pp = p->next;
            free(p->e), free(p);
        }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_tmpl(d, t, a);
}

/* a copy of a template's data with real views, or NULL when it names none of ours */
static void *tmpl_real(tl_dev *u, VkDescriptorUpdateTemplate t, const void *data)
{
    if (!data) return NULL;
    pthread_mutex_lock(&u->lock);
    tl_tmpl *p = u->tmpls[hk((uint64_t)(uintptr_t)t) & 255];
    while (p && p->t != t) p = p->next;
    uint8_t *c = NULL;
    for (uint32_t i = 0; p && i < p->n; i++)
        for (uint32_t k = 0; k < p->e[i].descriptorCount; k++) {
            size_t o = p->e[i].offset + (size_t)k * p->e[i].stride;
            const VkDescriptorImageInfo *ii = (const VkDescriptorImageInfo *)((const uint8_t *)data + o);
            if (!IS_FAKE_VIEW(ii->imageView)) continue;
            if (!c && (c = malloc(p->end)) != NULL) memcpy(c, data, p->end);
            if (c) ((VkDescriptorImageInfo *)(c + o))->imageView = real_view(u, ii->imageView);
        }
    pthread_mutex_unlock(&u->lock);
    return c;
}

static VKAPI_ATTR void VKAPI_CALL tl_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void *data)
{
    tl_dev *u = cur();
    void *c = tmpl_real(u, t, data);
    u->upd_tmpl(d, s, t, c ? c : data);
    free(c);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout l, uint32_t set,
                                                                      const void *data)
{
    tl_dev *u = cur();
    void *c = tmpl_real(u, t, data);
    u->push_tmpl(cb, t, l, set, c ? c : data);
    free(c);
}

/* ------------------------------------------------------------------ uploads kept, other uses of the image */

static tl_op *op_add(tl_img *m)
{
    if (m->nops == m->capops) {
        uint32_t c = m->capops ? 2 * m->capops : 4;
        tl_op *n = realloc(m->ops, c * sizeof(*n));
        if (!n) return NULL;
        m->ops = n, m->capops = c;
    }
    tl_op *o = &m->ops[m->nops++];
    memset(o, 0, sizeof(*o));
    return o;
}

static void cb_note(tl_dev *u, VkCommandBuffer cb, tl_img *m)
{
    tl_cb *c = cb_get(u, cb, 1);
    if (!c) return;
    if (c->n == c->cap) {
        uint32_t k = c->cap ? 2 * c->cap : 8;
        tl_img **n = realloc(c->imgs, k * sizeof(*n));
        if (!n) return;
        c->imgs = n, c->cap = k;
    }
    c->imgs[c->n++] = m;
}

/* lock held: an upload into a waiting image kept (1), or not keepable (0: the image is made, the copy goes on) */
static int keep_copy(tl_dev *u, VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r, const void *pnext_any)
{
    tl_img *m = img_get(u, i);
    if (!m || m->state != S_WAIT) return 0;
    tl_buf *sb = buf_get(u, b);
    VkDeviceSize msize = 0;
    int ok = sb && !pnext_any && l == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && vkb_mem_cpu_view(u->t, sb->mem, &msize, NULL, NULL);
    for (uint32_t k = 0; ok && k < n; k++) {
        uint64_t span = region_span(m->fmt, &r[k]);
        ok = span && r[k].imageSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && sb->off + r[k].bufferOffset + span <= msize;
    }
    tl_op *o = ok ? op_add(m) : NULL;
    if (!o || !(o->r = malloc(n * sizeof(*o->r)))) {
        if (o) m->nops--;
        if (u->logging)
            VKB_INFO("texlazy: an upload into a %ux%u fmt %d texture was not kept (%s); made now", m->w, m->h, (int)m->fmt,
                     !ok ? "source not readable, layout, chain or span past the buffer" : "no memory");
        make(u, m, 0);
        return 0;
    }
    o->kind = OP_COPY, o->cb = cb, o->src = sb->mem, o->src_off = sb->off, o->n = n;
    memcpy(o->r, r, n * sizeof(*r));
    m->pending++, u->pend_total++;
    cb_note(u, cb, m);
    return 1;
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    int kept = keep_copy(u, cb, b, i, l, n, r, NULL);
    pthread_mutex_unlock(&u->lock);
    if (!kept) u->cp_b2i(cb, b, i, l, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdCopyBufferToImage2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *ci)
{
    tl_dev *u = cur();
    int kept = 0;
    if (ci && ci->regionCount <= 256) {
        VkBufferImageCopy r[256];
        const void *any = ci->pNext;
        for (uint32_t k = 0; k < ci->regionCount; k++) {
            const VkBufferImageCopy2 *s = &ci->pRegions[k];
            r[k] = (VkBufferImageCopy){s->bufferOffset, s->bufferRowLength, s->bufferImageHeight, s->imageSubresource, s->imageOffset, s->imageExtent};
            if (s->pNext) any = s->pNext;
        }
        pthread_mutex_lock(&u->lock);
        kept = keep_copy(u, cb, ci->srcBuffer, ci->dstImage, ci->dstImageLayout, ci->regionCount, r, any);
        pthread_mutex_unlock(&u->lock);
    } else if (ci) {
        pthread_mutex_lock(&u->lock);
        use_img(u, ci->dstImage);
        pthread_mutex_unlock(&u->lock);
    }
    if (!kept) u->cp_b2i2(cb, ci);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n,
                                                        const VkImageSubresourceRange *r)
{
    tl_dev *u = cur();
    int kept = 0;
    pthread_mutex_lock(&u->lock);
    tl_img *m = img_get(u, i);
    if (m && m->state == S_WAIT) {
        tl_op *o = l == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && c && n ? op_add(m) : NULL;
        if (o && (o->rg = malloc(n * sizeof(*r))) != NULL) {
            o->kind = OP_CLEAR, o->cb = cb, o->n = n, o->clear = *c;
            memcpy(o->rg, r, n * sizeof(*r));
            m->pending++, u->pend_total++;
            cb_note(u, cb, m);
            kept = 1;
        } else {
            if (o) m->nops--;
            make(u, m, 0);
        }
    }
    pthread_mutex_unlock(&u->lock);
    if (!kept) u->clear(cb, i, l, c, n, r);
}

#define USE2(a, b)                       \
    do {                                 \
        tl_dev *u_ = cur();              \
        pthread_mutex_lock(&u_->lock);   \
        use_img(u_, a);                  \
        use_img(u_, b);                  \
        pthread_mutex_unlock(&u_->lock); \
    } while (0)

static VKAPI_ATTR void VKAPI_CALL tl_CmdCopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r)
{
    USE2(s, d);
    cur()->cp_i2i(cb, s, sl, d, dl, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2 *ci)
{
    if (ci) USE2(ci->srcImage, ci->dstImage);
    cur()->cp_i2i2(cb, ci);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdBlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r,
                                                  VkFilter f)
{
    USE2(s, d);
    cur()->blit(cb, s, sl, d, dl, n, r, f);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2 *ci)
{
    if (ci) USE2(ci->srcImage, ci->dstImage);
    cur()->blit2(cb, ci);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdResolveImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                                                     const VkImageResolve *r)
{
    USE2(s, d);
    cur()->resolve(cb, s, sl, d, dl, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdResolveImage2(VkCommandBuffer cb, const VkResolveImageInfo2 *ci)
{
    if (ci) USE2(ci->srcImage, ci->dstImage);
    cur()->resolve2(cb, ci);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkBuffer b, uint32_t n, const VkBufferImageCopy *r)
{
    USE2(s, VK_NULL_HANDLE);
    cur()->cp_i2b(cb, s, sl, b, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdCopyImageToBuffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2 *ci)
{
    if (ci) USE2(ci->srcImage, VK_NULL_HANDLE);
    cur()->cp_i2b2(cb, ci);
}

/* ------------------------------------------------------------------ barriers: those of waiting images left out, their layout kept */

/* lock held: 1 when the barrier is about a waiting image (left out) */
static int barrier_waits(tl_dev *u, VkImage i, VkImageLayout to)
{
    tl_img *m = img_get(u, i);
    if (!m || m->state != S_WAIT) return 0;
    m->lay = to;
    return 1;
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dep,
                                                        uint32_t nm, const VkMemoryBarrier *mb, uint32_t nb, const VkBufferMemoryBarrier *bb, uint32_t ni,
                                                        const VkImageMemoryBarrier *ib)
{
    tl_dev *u = cur();
    VkImageMemoryBarrier small[16], *keep = NULL;
    uint32_t nk = 0;
    if (ni) {
        pthread_mutex_lock(&u->lock);
        for (uint32_t k = 0; k < ni; k++) {
            if (!barrier_waits(u, ib[k].image, ib[k].newLayout)) {
                if (keep) keep[nk++] = ib[k];
                continue;
            }
            if (!keep) { /* the first left out: the ones before it kept */
                keep = ni <= 16 ? small : malloc(ni * sizeof(*keep));
                if (!keep) break;
                memcpy(keep, ib, k * sizeof(*keep));
                nk = k;
            }
        }
        pthread_mutex_unlock(&u->lock);
    }
    if (keep) {
        u->barrier(cb, src, dst, dep, nm, mb, nb, bb, nk, keep);
        if (keep != small) free(keep);
        return;
    }
    u->barrier(cb, src, dst, dep, nm, mb, nb, bb, ni, ib);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di)
{
    tl_dev *u = cur();
    if (!di || !di->imageMemoryBarrierCount) {
        u->barrier2(cb, di);
        return;
    }
    uint32_t ni = di->imageMemoryBarrierCount, nk = 0;
    VkImageMemoryBarrier2 *keep = NULL;
    pthread_mutex_lock(&u->lock);
    for (uint32_t k = 0; k < ni; k++) {
        const VkImageMemoryBarrier2 *b = &di->pImageMemoryBarriers[k];
        if (!barrier_waits(u, b->image, b->newLayout)) {
            if (keep) keep[nk++] = *b;
            continue;
        }
        if (!keep) {
            if (!(keep = malloc(ni * sizeof(*keep)))) break;
            memcpy(keep, di->pImageMemoryBarriers, k * sizeof(*keep));
            nk = k;
        }
    }
    pthread_mutex_unlock(&u->lock);
    if (!keep) {
        u->barrier2(cb, di);
        return;
    }
    VkDependencyInfo d2 = *di;
    d2.imageMemoryBarrierCount = nk, d2.pImageMemoryBarriers = keep;
    u->barrier2(cb, &d2);
    free(keep);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdWaitEvents(VkCommandBuffer cb, uint32_t ne, const VkEvent *ev, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                                                   uint32_t nm, const VkMemoryBarrier *mb, uint32_t nb, const VkBufferMemoryBarrier *bb, uint32_t ni,
                                                   const VkImageMemoryBarrier *ib)
{
    tl_dev *u = cur();
    if (ni) {
        pthread_mutex_lock(&u->lock);
        for (uint32_t k = 0; k < ni; k++) use_img(u, ib[k].image);
        pthread_mutex_unlock(&u->lock);
    }
    u->wait_ev(cb, ne, ev, src, dst, nm, mb, nb, bb, ni, ib);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdWaitEvents2(VkCommandBuffer cb, uint32_t ne, const VkEvent *ev, const VkDependencyInfo *di)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    for (uint32_t e = 0; di && e < ne; e++)
        for (uint32_t k = 0; k < di[e].imageMemoryBarrierCount; k++) use_img(u, di[e].pImageMemoryBarriers[k].image);
    pthread_mutex_unlock(&u->lock);
    u->wait_ev2(cb, ne, ev, di);
}

/* ------------------------------------------------------------------ command buffers and submits */

/* lock held: steps recorded into cb that never ran (reset, freed, begun again) are dropped */
static void cb_drop(tl_dev *u, VkCommandBuffer cb, int forget)
{
    unsigned b = hk((uint64_t)(uintptr_t)cb);
    tl_cb **pp = &u->cbs[b];
    while (*pp && (*pp)->cb != cb) pp = &(*pp)->next;
    tl_cb *c = *pp;
    if (!c) return;
    for (uint32_t j = 0; j < c->n; j++) {
        tl_img *m = c->imgs[j];
        if (!m) continue;
        uint32_t keep = 0;
        for (uint32_t s = 0; s < m->nops; s++)
            if (m->ops[s].cb == cb) {
                blob_free(u, m->ops[s].blob);
                free(m->ops[s].r), free(m->ops[s].rg);
                m->pending--, u->pend_total--;
            } else
                m->ops[keep++] = m->ops[s];
        m->nops = keep;
        for (uint32_t k = j + 1; k < c->n; k++)
            if (c->imgs[k] == m) c->imgs[k] = NULL;
    }
    c->n = 0;
    if (forget) {
        *pp = c->next;
        free(c->imgs), free(c);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *out)
{
    tl_dev *u = cur();
    VkResult r = u->alloc_cb(d, ai, out);
    if (r != VK_SUCCESS || !ai) return r;
    pthread_mutex_lock(&u->lock);
    for (uint32_t k = 0; k < ai->commandBufferCount; k++) {
        tl_cb *c = cb_get(u, out[k], 1);
        if (c) c->pool = ai->commandPool;
    }
    pthread_mutex_unlock(&u->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tl_FreeCommandBuffers(VkDevice d, VkCommandPool p, uint32_t n, const VkCommandBuffer *cbs)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    for (uint32_t k = 0; cbs && k < n; k++)
        if (cbs[k]) cb_drop(u, cbs[k], 1);
    pthread_mutex_unlock(&u->lock);
    u->free_cb(d, p, n, cbs);
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    cb_drop(u, cb, 0);
    pthread_mutex_unlock(&u->lock);
    return u->begin_cb(cb, bi);
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    cb_drop(u, cb, 0);
    pthread_mutex_unlock(&u->lock);
    return u->reset_cb(cb, f);
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_ResetCommandPool(VkDevice d, VkCommandPool p, VkCommandPoolResetFlags f)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    for (unsigned k = 0; u->pend_total && k < TL_BUCKETS; k++)
        for (tl_cb *c = u->cbs[k]; c; c = c->next)
            if (c->pool == p && c->n) cb_drop(u, c->cb, 0);
    pthread_mutex_unlock(&u->lock);
    return u->reset_pool(d, p, f);
}

static VKAPI_ATTR void VKAPI_CALL tl_DestroyCommandPool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a)
{
    tl_dev *u = cur();
    if (p) {
        pthread_mutex_lock(&u->lock);
        for (unsigned k = 0; k < TL_BUCKETS; k++)
            for (tl_cb *c = u->cbs[k], *n; c; c = n) {
                n = c->next;
                if (c->pool == p) cb_drop(u, c->cb, 1);
            }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_pool(d, p, a);
}

static VKAPI_ATTR void VKAPI_CALL tl_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *sec)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    for (uint32_t k = 0; sec && k < n; k++) { /* a secondary's kept steps run when the primary is submitted */
        tl_cb *c = cb_get(u, sec[k], 0);
        for (uint32_t j = 0; c && j < c->n; j++) {
            tl_img *m = c->imgs[j];
            if (!m) continue;
            for (uint32_t s = 0; s < m->nops; s++)
                if (m->ops[s].cb == sec[k]) m->ops[s].cb = cb;
            cb_note(u, cb, m);
        }
        if (c) c->n = 0;
    }
    pthread_mutex_unlock(&u->lock);
    u->exec(cb, n, sec);
}

/* lock held: cb is being submitted on q: its kept steps' bytes are read now; images made since are written in front of it */
static void cb_submitted(tl_dev *u, VkQueue q, VkCommandBuffer cb)
{
    tl_cb *c = cb_get(u, cb, 0);
    if (!c || !c->n) return;
    tl_img *made[64];
    uint32_t nmade = 0;
    for (uint32_t j = 0; j < c->n; j++) {
        tl_img *m = c->imgs[j];
        if (!m) continue;
        for (uint32_t k = j + 1; k < c->n; k++)
            if (c->imgs[k] == m) c->imgs[k] = NULL;
        for (uint32_t s = 0; s < m->nops; s++) {
            tl_op *o = &m->ops[s];
            if (o->cb != cb) continue;
            if (o->kind == OP_COPY) {
                uint64_t total = 0;
                for (uint32_t r = 0; r < o->n; r++) total += (region_span(m->fmt, &o->r[r]) + 15) & ~15ull;
                tl_blob *b = calloc(1, sizeof(*b));
                VkDeviceSize msize = 0;
                const uint8_t *base = vkb_mem_cpu_view(u->t, o->src, &msize, NULL, NULL);
                if (b && (b->ram = malloc(total ? total : 1)) != NULL && base) {
                    uint64_t at = 0;
                    for (uint32_t r = 0; r < o->n; r++) {
                        uint64_t span = region_span(m->fmt, &o->r[r]);
                        uint64_t from = o->src_off + o->r[r].bufferOffset;
                        if (from + span <= msize) memcpy(b->ram + at, base + from, span);
                        o->r[r].bufferOffset = at;
                        at += (span + 15) & ~15ull;
                    }
                    b->len = total;
                    o->blob = b;
                    u->ram_live += total;
                } else {
                    if (b) free(b->ram);
                    free(b);
                    VKB_WARN("texlazy: an upload into a %ux%u texture could not be kept; it stays undefined", m->w, m->h);
                }
            }
            if (m->state == S_WAIT) {
                o->cb = VK_NULL_HANDLE;
                m->pending--, u->pend_total--;
                if (o->blob) blob_queue(u, o->blob);
            }
        }
        if (m->state == S_MADE && !m->standin && nmade < 64) made[nmade++] = m;
    }
    c->n = 0;
    if (nmade) upload_now(u, q, made, nmade, 1, cb); /* in front of the app's submit, on its queue */
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    for (uint32_t s = 0; si && s < n; s++)
        for (uint32_t k = 0; k < si[s].commandBufferCount; k++) cb_submitted(u, q, si[s].pCommandBuffers[k]);
    pthread_mutex_unlock(&u->lock);
    return u->submit(q, n, si, f);
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f)
{
    tl_dev *u = cur();
    pthread_mutex_lock(&u->lock);
    for (uint32_t s = 0; si && s < n; s++)
        for (uint32_t k = 0; k < si[s].commandBufferInfoCount; k++) cb_submitted(u, q, si[s].pCommandBufferInfos[k].commandBuffer);
    pthread_mutex_unlock(&u->lock);
    return u->submit2(q, n, si, f);
}

static void q_note(tl_dev *u, VkQueue q, uint32_t family)
{
    pthread_mutex_lock(&u->lock);
    uint32_t i = 0;
    while (i < u->nq && u->qs[i].q != q) i++;
    if (i == u->nq && u->nq < 16) u->qs[u->nq++] = (tl_q){q, family};
    pthread_mutex_unlock(&u->lock);
}

static VKAPI_ATTR void VKAPI_CALL tl_GetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue *q)
{
    tl_dev *u = cur();
    u->get_q(d, family, index, q);
    if (q && *q) q_note(u, *q, family);
}

static VKAPI_ATTR void VKAPI_CALL tl_GetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2 *qi, VkQueue *q)
{
    tl_dev *u = cur();
    u->get_q2(d, qi, q);
    if (qi && q && *q) q_note(u, *q, qi->queueFamilyIndex);
}

/* ------------------------------------------------------------------ staging buffers: buffer -> memory */

static VKAPI_ATTR VkResult VKAPI_CALL tl_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory mem, VkDeviceSize off)
{
    tl_dev *u = cur();
    VkResult r = u->bind_buf(d, b, mem, off);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&u->lock);
        tl_buf *x = buf_get(u, b);
        if (!x && (x = calloc(1, sizeof(*x))) != NULL) {
            unsigned k = hk((uint64_t)(uintptr_t)b);
            x->b = b, x->next = u->bufs[k], u->bufs[k] = x;
        }
        if (x) x->mem = mem, x->off = off;
        pthread_mutex_unlock(&u->lock);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL tl_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *bi)
{
    tl_dev *u = cur();
    VkResult r = u->bind_buf2(d, n, bi);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&u->lock);
        for (uint32_t k = 0; k < n; k++) {
            tl_buf *x = buf_get(u, bi[k].buffer);
            if (!x && (x = calloc(1, sizeof(*x))) != NULL) {
                unsigned h = hk((uint64_t)(uintptr_t)bi[k].buffer);
                x->b = bi[k].buffer, x->next = u->bufs[h], u->bufs[h] = x;
            }
            if (x) x->mem = bi[k].memory, x->off = bi[k].memoryOffset;
        }
        pthread_mutex_unlock(&u->lock);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tl_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a)
{
    tl_dev *u = cur();
    if (b) {
        pthread_mutex_lock(&u->lock);
        tl_buf **pp = &u->bufs[hk((uint64_t)(uintptr_t)b)];
        while (*pp && (*pp)->b != b) pp = &(*pp)->next;
        if (*pp) {
            tl_buf *x = *pp;
            *pp = x->next;
            free(x);
        }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_buf(d, b, a);
}

/* ------------------------------------------------------------------ the background maker and the line */

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* lock held */
static void line(tl_dev *u)
{
    uint32_t nw = 0;
    for (unsigned k = 0; k < TL_BUCKETS; k++)
        for (tl_img *m = u->imgs[k]; m; m = m->next) nw += m->state == S_WAIT;
    uint32_t n = u->nms < TL_SAMPLES ? u->nms : TL_SAMPLES;
    double s[TL_SAMPLES];
    memcpy(s, u->ms, n * sizeof(*s));
    qsort(s, n, sizeof(*s), cmp_d);
    VKB_INFO("texlazy: %u waiting %.1f MB (file %.1f MB, RAM %.1f MB), made %llu (first use %llu, background %llu, stand-in %llu), make ms p50 %.2f "
             "p99 %.2f max %.2f, uploaded at first use %.1f MB (waited for a free upload slot %llu times, %d slots)",
             nw, MB(u->wait_bytes), MB(u->file_live), MB(u->ram_live), (unsigned long long)(u->n_made_use + u->n_made_bg),
             (unsigned long long)u->n_made_use, (unsigned long long)u->n_made_bg, (unsigned long long)u->n_standin, n ? s[n / 2] : 0.0,
             n ? s[(n * 99) / 100 < n ? (n * 99) / 100 : n - 1] : 0.0, n ? s[n - 1] : 0.0, MB(u->upload_bytes), (unsigned long long)u->slot_waits, TL_SLOTS);
    if (u->written)
        VKB_INFO("texlazy: file %.1f MB written at %.0f MB/s (%.1f ms writing)", MB(u->written), u->write_ns ? MB(u->written) / (u->write_ns / 1e9) : 0.0,
                 u->write_ns / 1e6);
}

static void *bg_main(void *arg)
{
    tl_dev *u = arg;
    vkb_srv_set_current_table(u->t);
    struct timespec ts = {0, (long)(u->bg_gap * 1e9)};
    while (!__atomic_load_n(&u->stop, __ATOMIC_ACQUIRE)) {
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&u->lock);
        double now = tl_now();
        if (now - u->last_line >= u->period) {
            u->last_line = now;
            uint64_t fm = free_mb(u);
            int off = fm < 2048;
            if (off != u->disk_off)
                VKB_INFO("texlazy: %s: the cache dir has %llu MB free", off ? "off for new textures" : "on again", (unsigned long long)fm);
            u->disk_off = off;
            line(u);
        }
        slots_reap(u, 0);
        if (!mem_low_now(u)) { /* memory is fine: one waiting texture made (the oldest without steps pending) */
            tl_img *best = NULL;
            for (unsigned k = 0; k < TL_BUCKETS; k++)
                for (tl_img *m = u->imgs[k]; m; m = m->next)
                    if (m->state == S_WAIT && !m->pending && m->mem && (!best || m->t_wait < best->t_wait)) best = m;
            if (best) make(u, best, 1);
            else if (u->bg_run) {
                VKB_INFO("texlazy: background made %u in %.0f ms (closest gap %.1f ms) once memory was fine", u->bg_run,
                         (u->bg_last - u->bg_first) * 1e3, u->bg_run > 1 ? u->bg_gap_min * 1e3 : 0.0);
                u->bg_run = 0;
            }
        }
        pthread_mutex_unlock(&u->lock);
    }
    return NULL;
}

/* ------------------------------------------------------------------ install */

static const vkb_dispatch *below_of[4096];

const vkb_dispatch *vkb_texlazy_below(vkb_srv_table *t)
{
    return t && t->id < 4096 && below_of[t->id] ? below_of[t->id] : &t->dt;
}

/* The app's per-game choice (Default / On / Off, Default = Auto): VKBRIDGE_TEXLAZY_GAMES=<app id>:1|0,...;
 * 1 / 0 for this process's game, -1 when it is not listed */
static int game_choice(vkb_srv_table *t)
{
    const char *g = vkb_srv_env("VKBRIDGE_TEXLAZY_GAMES");
    char id[24];
    if (!g || !*g || !t->proc || !vkb_preset_appid(t->proc, id, sizeof(id))) return -1;
    size_t n = strlen(id);
    for (const char *c = g; *c;) {
        if (!strncmp(c, id, n) && c[n] == ':' && (c[n + 1] == '0' || c[n + 1] == '1') && (!c[n + 2] || c[n + 2] == ',')) return c[n + 1] - '0';
        const char *comma = strchr(c, ',');
        if (!comma) break;
        c = comma + 1;
    }
    return -1;
}

void vkb_texlazy_device_init(vkb_srv_table *t)
{
    /* The RAM line (auto): phones under 8.3 GB (8 GB phones report 7.2-7.7 GB). G2 (X826B, Sekiro, 12-09): -484 MB of GPU memory,
     * a first use p50 3.2 / p99 17 / max 34 ms, the camera turn within the plain arms' spread; a weak 8 GB phone is estimated 2-3x
     * slower per first use (5-15 ms, max 40-100). Under the line the memory is what kills games and the hitch only comes while memory
     * is low (MemAvailable < RAM/8, vkb_mem_low); over it (12 GB and up) memory is rarely low and the hitch buys nothing. */
    if (t->id >= 4096) return;
    const char *v = vkb_srv_env("VKBRIDGE_TEXLAZY");
    int game = game_choice(t);
    const char *why = NULL;
    if (game == 1) v = "force", why = "this game On";
    else if (game == 0) return;  /* this game Off */
    if (!v || !*v || !strcmp(v, "0")) return;
    int force = !strcmp(v, "force"), autom = !strcmp(v, "auto");
    uint64_t ram = vkb_memtotal_mb();
    if (!force && ram >= 8500) {
        if (!autom) VKB_INFO("texlazy: off: RAM %llu MB (VKBRIDGE_TEXLAZY=1 is on only under 8.3 GB)", (unsigned long long)ram);
        return;
    }
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkAllocateMemory || !dt->vkBindImageMemory || !dt->vkCreateImage || !dt->vkCreateImageView || !dt->vkUpdateDescriptorSets ||
        !dt->vkCmdCopyBufferToImage || !dt->vkQueueSubmit || !dt->vkGetDeviceQueue || !dt->vkCmdPipelineBarrier || !dt->vkCreateFence ||
        !dt->vkBindBufferMemory || !dt->vkCreateCommandPool || !t->real.vkMapMemory || !t->real.vkFreeMemory) {
        VKB_WARN("device %u: texlazy: calls missing; off", t->id);
        return;
    }
    tl_dev *u = calloc(1, sizeof(*u));
    vkb_dispatch *below = malloc(sizeof(*below));
    if (!u || !below) {
        free(u), free(below);
        return;
    }
    *below = *dt; /* what the layers beneath this one answer */
    u->t = t, u->force = force, u->fd = -1;
    pthread_mutex_init(&u->lock, NULL);
    pthread_cond_init(&u->qcond, NULL);
    const char *e;
    u->logging = (e = vkb_srv_env("VKBRIDGE_TEXLAZY_LOG")) && atoi(e) > 0;
    u->period = (e = vkb_srv_env("VKBRIDGE_TEXLAZY_PERIOD_S")) && atof(e) > 0 ? atof(e) : 10.0;
    u->bg_gap = (e = vkb_srv_env("VKBRIDGE_TEXLAZY_BG_MS")) && atof(e) > 0 ? atof(e) / 1e3 : 0.010;
    u->low_s = (e = vkb_srv_env("VKBRIDGE_TEST_TEXLAZY_LOW_S")) && atof(e) > 0 ? atof(e) : 0;
    u->fail_test = (e = vkb_srv_env("VKBRIDGE_TEST_TEXLAZY_FAIL")) ? atoi(e) : 0;
    u->write_fail_test = (e = vkb_srv_env("VKBRIDGE_TEST_TEXLAZY_WRITEFAIL")) && atoi(e) > 0;
    u->free_mb_test = (e = vkb_srv_env("VKBRIDGE_TEST_TEXLAZY_FREE_MB")) ? strtoull(e, NULL, 10) : 0;
    u->start = u->last_line = tl_now();
    t->real.vkGetPhysicalDeviceMemoryProperties(t->physical, &u->mp);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0};
    if (dt->vkCreateFence(t->device, &fci, NULL, &u->fence) != VK_SUCCESS) {
        free(u), free(below);
        return;
    }
    /* the file: unnamed, in the cache dir */
    const char *cd = vkb_pcache_dir();
    snprintf(u->dir, sizeof(u->dir), "%s/texlazy", cd && *cd ? cd : ".");
    if (vkb_cache_subdir("texlazy") == 0 || access(u->dir, W_OK) == 0) u->fd = open(u->dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (u->fd < 0) VKB_WARN("texlazy: no file in %s (%s): waiting textures' bytes stay in RAM", u->dir, strerror(errno));
    uint64_t fm = free_mb(u);
    u->disk_off = fm < 2048;
    below_of[t->id] = below;
#define HOOK(f, mine, saved) \
    if (dt->f) u->saved = dt->f, dt->f = mine
    HOOK(vkAllocateMemory, tl_AllocateMemory, alloc);
    HOOK(vkBindImageMemory, tl_BindImageMemory, bind);
    HOOK(vkBindImageMemory2, tl_BindImageMemory2, bind2);
    HOOK(vkSetDeviceMemoryPriorityEXT, tl_SetDeviceMemoryPriorityEXT, prio);
    HOOK(vkGetDeviceMemoryCommitment, tl_GetDeviceMemoryCommitment, commit);
    HOOK(vkCreateImage, tl_CreateImage, create_img);
    HOOK(vkDestroyImage, tl_DestroyImage, destroy_img);
    u->reqs = dt->vkGetImageMemoryRequirements;
    HOOK(vkCreateImageView, tl_CreateImageView, create_view);
    HOOK(vkDestroyImageView, tl_DestroyImageView, destroy_view);
    if (dt->vkCreateDescriptorUpdateTemplate && dt->vkDestroyDescriptorUpdateTemplate && dt->vkUpdateDescriptorSetWithTemplate) {
        HOOK(vkCreateDescriptorUpdateTemplate, tl_CreateDescriptorUpdateTemplate, create_tmpl);
        HOOK(vkDestroyDescriptorUpdateTemplate, tl_DestroyDescriptorUpdateTemplate, destroy_tmpl);
        HOOK(vkUpdateDescriptorSetWithTemplate, tl_UpdateDescriptorSetWithTemplate, upd_tmpl);
        HOOK(vkCmdPushDescriptorSetWithTemplate, tl_CmdPushDescriptorSetWithTemplate, push_tmpl);
    }
    HOOK(vkUpdateDescriptorSets, tl_UpdateDescriptorSets, upd);
    HOOK(vkCmdPushDescriptorSet, tl_CmdPushDescriptorSet, push);
    HOOK(vkCmdPushDescriptorSet2, tl_CmdPushDescriptorSet2, push2);
    HOOK(vkCmdCopyBufferToImage, tl_CmdCopyBufferToImage, cp_b2i);
    HOOK(vkCmdCopyBufferToImage2, tl_CmdCopyBufferToImage2, cp_b2i2);
    HOOK(vkCmdCopyImage, tl_CmdCopyImage, cp_i2i);
    HOOK(vkCmdCopyImage2, tl_CmdCopyImage2, cp_i2i2);
    HOOK(vkCmdBlitImage, tl_CmdBlitImage, blit);
    HOOK(vkCmdBlitImage2, tl_CmdBlitImage2, blit2);
    HOOK(vkCmdResolveImage, tl_CmdResolveImage, resolve);
    HOOK(vkCmdResolveImage2, tl_CmdResolveImage2, resolve2);
    HOOK(vkCmdCopyImageToBuffer, tl_CmdCopyImageToBuffer, cp_i2b);
    HOOK(vkCmdCopyImageToBuffer2, tl_CmdCopyImageToBuffer2, cp_i2b2);
    HOOK(vkCmdClearColorImage, tl_CmdClearColorImage, clear);
    HOOK(vkCmdPipelineBarrier, tl_CmdPipelineBarrier, barrier);
    HOOK(vkCmdPipelineBarrier2, tl_CmdPipelineBarrier2, barrier2);
    HOOK(vkCmdWaitEvents, tl_CmdWaitEvents, wait_ev);
    HOOK(vkCmdWaitEvents2, tl_CmdWaitEvents2, wait_ev2);
    HOOK(vkCmdExecuteCommands, tl_CmdExecuteCommands, exec);
    HOOK(vkQueueSubmit, tl_QueueSubmit, submit);
    HOOK(vkQueueSubmit2, tl_QueueSubmit2, submit2);
    HOOK(vkGetDeviceQueue, tl_GetDeviceQueue, get_q);
    HOOK(vkGetDeviceQueue2, tl_GetDeviceQueue2, get_q2);
    HOOK(vkAllocateCommandBuffers, tl_AllocateCommandBuffers, alloc_cb);
    HOOK(vkFreeCommandBuffers, tl_FreeCommandBuffers, free_cb);
    HOOK(vkBeginCommandBuffer, tl_BeginCommandBuffer, begin_cb);
    HOOK(vkResetCommandBuffer, tl_ResetCommandBuffer, reset_cb);
    HOOK(vkResetCommandPool, tl_ResetCommandPool, reset_pool);
    HOOK(vkDestroyCommandPool, tl_DestroyCommandPool, destroy_pool);
    HOOK(vkBindBufferMemory, tl_BindBufferMemory, bind_buf);
    HOOK(vkBindBufferMemory2, tl_BindBufferMemory2, bind_buf2);
    HOOK(vkDestroyBuffer, tl_DestroyBuffer, destroy_buf);
#undef HOOK
    devs[t->id] = u;
    __atomic_store_n(&last_dev, u, __ATOMIC_RELEASE);
    __atomic_store_n(&vkb_texlazy_used, 1, __ATOMIC_RELEASE);
    u->threads = pthread_create(&u->bg_thread, NULL, bg_main, u) == 0;
    u->threads |= (pthread_create(&u->wr_thread, NULL, wr_main, u) == 0) << 1;
    char src[64];
    if (why) snprintf(src, sizeof(src), "%s", why);
    else snprintf(src, sizeof(src), "VKBRIDGE_TEXLAZY=%s", v);
    VKB_INFO("device %u: texlazy on (%s%s, RAM %llu MB): sampled-only textures of 256 KB or more in memory of their own get it "
             "at their first use%s; file %s (%llu MB free)%s",
             t->id, src, force ? ": always" : ": while memory is low", (unsigned long long)ram, u->logging ? " (a line per texture)" : "",
             u->fd >= 0 ? u->dir : "none", (unsigned long long)fm, u->disk_off ? "; off for new textures: under 2 GB free" : "");
    if (u->disk_off) VKB_INFO("texlazy: off for new textures: the cache dir has %llu MB free", (unsigned long long)fm);
}

/* at the device's end, before the memory code frees what the app left: our threads stop, what we made is let go */
void vkb_texlazy_device_destroy(vkb_srv_table *t)
{
    tl_dev *u = t && t->id < 4096 ? devs[t->id] : NULL;
    if (!u) return;
    __atomic_store_n(&u->stop, 1, __ATOMIC_RELEASE);
    pthread_mutex_lock(&u->lock);
    pthread_cond_broadcast(&u->qcond);
    pthread_mutex_unlock(&u->lock);
    if (u->threads & 1) pthread_join(u->bg_thread, NULL);
    if (u->threads & 2) pthread_join(u->wr_thread, NULL);
    pthread_mutex_lock(&u->lock);
    line(u);
    VkDevice d = t->device;
    for (unsigned k = 0; k < TL_BUCKETS; k++) {
        for (tl_view *w = u->views[k], *n; w; w = n) n = w->next, view_free(u, w);
        for (tl_img *m = u->imgs[k], *n; m; m = n) n = m->next, op_free_all(u, m), free(m);
        for (tl_mem *m = u->mems[k], *n; m; m = n) { /* the app's memory objects stay in the memory code's list: their real part freed here */
            n = m->next;
            if (m->real) t->real.vkFreeMemory(d, m->real, NULL);
            free(m);
        }
        for (tl_cb *c = u->cbs[k], *n; c; c = n) n = c->next, free(c->imgs), free(c);
        for (tl_buf *x = u->bufs[k], *n; x; x = n) n = x->next, free(x);
    }
    for (int k = 0; k < 256; k++)
        for (tl_tmpl *p = u->tmpls[k], *n; p; p = n) n = p->next, free(p->e), free(p);
    for (tl_blob *b = u->qhead, *n; b; b = n) n = b->qnext, free(b->ram), free(b);
    const vkb_dispatch *below = below_of[t->id];
    slots_reap(u, 1);
    for (int i = 0; i < TL_SLOTS; i++)
        if (u->slot[i].f) below->vkDestroyFence(d, u->slot[i].f, NULL);
    for (uint32_t i = 0; i < u->npools; i++) below->vkDestroyCommandPool(d, u->pool[i], NULL);
    below->vkDestroyFence(d, u->fence, NULL);
    pthread_mutex_unlock(&u->lock);
    if (u->fd >= 0) close(u->fd);
    devs[t->id] = NULL;
    if (__atomic_load_n(&last_dev, __ATOMIC_ACQUIRE) == u) __atomic_store_n(&last_dev, NULL, __ATOMIC_RELEASE);
    /* u, below_of[t->id] stay: a call of the app's still in a hook may hold them (a few KB per device) */
}
