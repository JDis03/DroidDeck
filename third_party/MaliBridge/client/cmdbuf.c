/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Command buffers: vkCmd* calls are encoded into the command buffer's own stream (no round trip
 * each); vkEndCommandBuffer sends the stream in one message and the server replays it.
 *
 * Stream entry: u32 command id, u32 payload bytes, payload (8-aligned), padded to 8.
 */
#define _GNU_SOURCE
#include "vkb_client.h"
#include "gen/vkb_client_gen.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static __thread vkb_cmdbuf *tls_encoding;

int vkb_cb_begin_is_secondary(const VkCommandBufferBeginInfo *s)
{
    (void)s;
    return tls_encoding && tls_encoding->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
}

vkb_enc *vkb_cmd_record_begin(VkCommandBuffer commandBuffer, uint32_t cmd)
{
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    if (!cb->recording) {
        VKB_ONCE(VKB_LOG_WARN, "%s on a command buffer that is not recording (ignored; logged once)", vkb_cmd_names[cmd]);
        return NULL;
    }
    if (cb->bs) vkb_bs_note_cmd(cb, cmd);
    vkb_enc *e = &cb->stream;
    /* entries start 8-aligned */
    while (e->len & 7) vkb_enc_u8(e, 0);
    vkb_enc_u32(e, cmd);
    vkb_enc_u32(e, 0);
    cb->entry = e->len;
    return e;
}

void vkb_cmd_record_end(VkCommandBuffer commandBuffer)
{
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    vkb_enc *e = &cb->stream;
    if (e->oom) {
        cb->broken = 1;
        return;
    }
    if (e->nfds) {
        VKB_ERR("internal: a recorded command carries a file descriptor");
        cb->broken = 1;
        e->nfds = 0;
    }
    uint32_t n = (uint32_t)(e->len - cb->entry);
    memcpy(e->buf + cb->entry - 4, &n, 4);
}

/* ------------------------------------------------------------------ recordings that may never be submitted
 * vkd3d's mb_copy_tee records a command list twice and submits one form (The Witcher 3: the other form was picked in 10 of 26,179
 * submits), yet the server replayed both: +8 ms of its CPU a frame. A recording begun with VKB_CB_USAGE_SPECULATIVE stays in its stream
 * at vkEndCommandBuffer; a submit that names it sends it first, in order; its next begin, its reset, its pool's reset, its free drop
 * it. Kept bytes over VKBRIDGE_SPECBUF_MB (default 64) are sent at the end as any other recording's. VKBRIDGE_SPECBUF=0: never kept. */
static size_t spec_bytes, spec_peak;                  /* kept now / the most kept (atomic) */
static uint64_t spec_kept, spec_sent, spec_dropped, spec_over; /* recordings (atomic) */

static size_t spec_cap(void)
{
    static int64_t cap = -1;
    int64_t v = __atomic_load_n(&cap, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *on = getenv("VKBRIDGE_SPECBUF"), *mb = getenv("VKBRIDGE_SPECBUF_MB");
        v = on && !strcmp(on, "0") ? 0 : mb && *mb ? atoll(mb) << 20 : 64ll << 20;
        if (v < 0) v = 0;
        __atomic_store_n(&cap, v, __ATOMIC_RELAXED);
    }
    return (size_t)v;
}

/* at most every 10 s, as recordings are kept (a submit names one of them hardly ever) */
static void spec_log(void)
{
    static uint64_t last;
    uint64_t kept = __atomic_load_n(&spec_kept, __ATOMIC_RELAXED);
    if (!kept) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec, was = __atomic_load_n(&last, __ATOMIC_RELAXED);
    if (now < was + 10 || !__atomic_compare_exchange_n(&last, &was, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    VKB_INFO("recordings kept until a submit names them: %llu so far, %llu sent, %llu dropped, %llu over the limit; kept now %zu KB, at most %zu KB",
             (unsigned long long)kept, (unsigned long long)__atomic_load_n(&spec_sent, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&spec_dropped, __ATOMIC_RELAXED), (unsigned long long)__atomic_load_n(&spec_over, __ATOMIC_RELAXED),
             __atomic_load_n(&spec_bytes, __ATOMIC_RELAXED) >> 10, __atomic_load_n(&spec_peak, __ATOMIC_RELAXED) >> 10);
}

static int spec_keep(vkb_cmdbuf *cb)
{
    if (!vkb_async_results()) return 0; /* each end waits for the server's answer then */
    size_t n = cb->stream.len, now = __atomic_add_fetch(&spec_bytes, n, __ATOMIC_RELAXED);
    if (!n || now > spec_cap()) {
        __atomic_sub_fetch(&spec_bytes, n, __ATOMIC_RELAXED);
        __atomic_add_fetch(&spec_over, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (now > __atomic_load_n(&spec_peak, __ATOMIC_RELAXED)) __atomic_store_n(&spec_peak, now, __ATOMIC_RELAXED);
    __atomic_add_fetch(&spec_kept, 1, __ATOMIC_RELAXED);
    cb->held = n;
    spec_log();
    return 1;
}

/* the kept recording is sent (sent = 1) or dropped */
static void spec_let_go(vkb_cmdbuf *cb, int sent)
{
    if (!cb->held) return;
    __atomic_sub_fetch(&spec_bytes, cb->held, __ATOMIC_RELAXED);
    __atomic_add_fetch(sent ? &spec_sent : &spec_dropped, 1, __ATOMIC_RELAXED);
    cb->held = 0;
}

static void stream_reset(vkb_cmdbuf *cb)
{
    spec_let_go(cb, 0);
    vkb_stream_recycle(&cb->stream, &cb->stream_stat);
    cb->recording = 0;
    cb->broken = 0;
    if (cb->bs) vkb_bs_reset(cb);
}

/* ------------------------------------------------------------------ pools */

static vkb_cmdpool *pool_get(vkb_device *dev, VkCommandPool pool, int create)
{
    vkb_cmdpool *p = vkb_map_get(&dev->pools, (uint64_t)pool);
    if (!p && create) {
        p = calloc(1, sizeof(*p));
        p->family = UINT32_MAX;
        vkb_map_put(&dev->pools, (uint64_t)pool, p);
    }
    return p;
}

static void cmdbuf_free(vkb_cmdbuf *cb)
{
    spec_let_go(cb, 0);
    vkb_enc_free(&cb->stream);
    vkb_bs_free(cb);
    free(cb->qops);
    free(cb->evops);
    free(cb);
}

void vkb_cmdpool_free(vkb_cmdpool *p)
{
    free(p->spare[0]);
    free(p->spare[1]);
    vkb_cmdbuf *cb = p->head;
    while (cb) {
        vkb_cmdbuf *n = cb->pool_next;
        cmdbuf_free(cb);
        cb = n;
    }
    free(p);
}

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo *pCreateInfo,
                                                          const VkAllocationCallbacks *pAllocator, VkCommandPool *pCommandPool)
{
    VkResult r = vkb_wire_vkCreateCommandPool(device, pCreateInfo, pAllocator, pCommandPool);
    if (r != VK_SUCCESS) return r;
    vkb_device *dev = vkb_dev(device);
    pthread_mutex_lock(&dev->lock);
    vkb_cmdpool *p = pool_get(dev, *pCommandPool, 1);
    if (p) p->family = pCreateInfo->queueFamilyIndex;
    pthread_mutex_unlock(&dev->lock);
    return r;
}

/* command buffer allocation (ER's loader threads waited 1.0-1.27 s of every 10.7 s for 184-211 allocates each, 4.8-6.2 ms apiece in the drop
 * windows: a vkAllocateCommandBuffers is a synchronous request and waits behind the process's whole queue of async replays, a
 * fast-created vkCreateImage on the same thread took 0.25 ms). The client asks for more than the app wants and keeps the rest: the
 * next allocates from that pool and level are answered here, no round trip. Real server handles, nothing to translate; a pool's
 * reset, destroy and the app's frees behave as the driver's (spares sit in the pool's list). The first allocate of a pool is exact
 * (a pool that makes one costs nothing), then the extra grows 1, 3, 7, 15, 31 with every fetch, so a pool holds at most about as
 * many spares as it has handed out. VKBRIDGE_CBSPARE=0 off, =N cap (default 32, at most 64). */
static uint32_t spare_cap(void)
{
    static int cap = -1;
    if (cap < 0) {
        const char *v = getenv("VKBRIDGE_CBSPARE");
        cap = v ? atoi(v) : 32;
        if (cap < 0) cap = 0;
        if (cap > 64) cap = 64;
    }
    return (uint32_t)cap;
}

/* links a new buffer into its pool's list (dev->lock held) */
static void cb_link(vkb_cmdpool *p, VkCommandPool pool, VkCommandBufferLevel level, VkCommandBuffer h)
{
    vkb_cmdbuf *cb = vkb_cb(h);
    if (!cb) return;
    cb->pool = pool;
    cb->level = level;
    cb->family = p->family;
    cb->pool_next = p->head;
    cb->pool_prev = NULL;
    if (p->head) p->head->pool_prev = cb;
    p->head = cb;
}

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *pAllocateInfo,
                                                               VkCommandBuffer *pCommandBuffers)
{
    vkb_device *dev = vkb_dev(device);
    uint32_t n = pAllocateInfo->commandBufferCount, cap = spare_cap();
    int lv = pAllocateInfo->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    int batch = cap && n && n <= 32 && pAllocateInfo->pNext == NULL;
    uint32_t extra = 0, have = 0;
    VkCommandBuffer tmp_small[64], *tmp = NULL;
    if (batch) {
        pthread_mutex_lock(&dev->lock);
        vkb_cmdpool *p = pool_get(dev, pAllocateInfo->commandPool, 0);
        if (p) {
            have = p->nspare[lv] < n ? p->nspare[lv] : n;
            for (uint32_t i = 0; i < have; i++) pCommandBuffers[i] = (VkCommandBuffer)p->spare[lv][--p->nspare[lv]];
            if (have == n) {
                pthread_mutex_unlock(&dev->lock);
                return VK_SUCCESS;
            }
            extra = p->want[lv] == UINT32_MAX ? 0 : p->want[lv] < cap ? p->want[lv] : cap; /* UINT32_MAX: a bigger batch was refused here */
        }
        pthread_mutex_unlock(&dev->lock);
    }
    uint32_t need = n - have;
    VkCommandBufferAllocateInfo ai = *pAllocateInfo;
    ai.commandBufferCount = need + extra;
    if (extra) {
        tmp = need + extra <= 64 ? tmp_small : malloc((size_t)(need + extra) * sizeof(*tmp));
        if (!tmp) extra = 0, ai.commandBufferCount = need;
    }
    VkResult r = vkb_wire_vkAllocateCommandBuffers(device, &ai, extra ? tmp : pCommandBuffers + have);
    if (r != VK_SUCCESS && extra) {
        /* the bigger batch was refused: the exact count, and no extras for this pool from now on */
        tmp = NULL;
        pthread_mutex_lock(&dev->lock);
        vkb_cmdpool *p = pool_get(dev, pAllocateInfo->commandPool, 0);
        if (p) p->want[lv] = UINT32_MAX;
        pthread_mutex_unlock(&dev->lock);
        extra = 0;
        ai.commandBufferCount = need;
        r = vkb_wire_vkAllocateCommandBuffers(device, &ai, pCommandBuffers + have);
    }
    if (r != VK_SUCCESS) {
        /* what the spares gave goes back on the pool's stack: the app never saw them */
        pthread_mutex_lock(&dev->lock);
        vkb_cmdpool *p = pool_get(dev, pAllocateInfo->commandPool, 0);
        for (uint32_t i = 0; p && i < have; i++) p->spare[lv][p->nspare[lv]++] = vkb_cb(pCommandBuffers[i]);
        pthread_mutex_unlock(&dev->lock);
        for (uint32_t i = 0; i < n; i++) pCommandBuffers[i] = VK_NULL_HANDLE;
        if (tmp && tmp != tmp_small) free(tmp);
        return r;
    }
    pthread_mutex_lock(&dev->lock);
    vkb_cmdpool *p = pool_get(dev, pAllocateInfo->commandPool, 1);
    if (extra) {
        for (uint32_t i = 0; i < need; i++) pCommandBuffers[have + i] = tmp[i];
        if (p->nspare[lv] + extra > p->capspare[lv]) {
            uint32_t nc = p->capspare[lv] ? p->capspare[lv] * 2 : 8;
            while (nc < p->nspare[lv] + extra) nc *= 2;
            vkb_cmdbuf **ns = realloc(p->spare[lv], (size_t)nc * sizeof(*ns));
            if (ns) p->spare[lv] = ns, p->capspare[lv] = nc;
        }
        for (uint32_t i = 0; i < extra; i++) {
            VkCommandBuffer h = tmp[need + i];
            cb_link(p, pAllocateInfo->commandPool, pAllocateInfo->level, h); /* in the pool's list either way: its destroy frees it */
            if (p->nspare[lv] < p->capspare[lv]) p->spare[lv][p->nspare[lv]++] = vkb_cb(h);
        }
        uint32_t w = p->want[lv] == UINT32_MAX ? UINT32_MAX : p->want[lv] * 2 + 1;
        p->want[lv] = w == UINT32_MAX ? w : w < cap ? w : cap;
    } else if (batch && p->want[lv] == 0) {
        p->want[lv] = 1; /* the pool's second fetch asks for one more, then it grows */
    }
    for (uint32_t i = 0; i < need; i++) cb_link(p, pAllocateInfo->commandPool, pAllocateInfo->level, pCommandBuffers[have + i]);
    pthread_mutex_unlock(&dev->lock);
    if (tmp && tmp != tmp_small) free(tmp);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool, uint32_t commandBufferCount,
                                                       const VkCommandBuffer *pCommandBuffers)
{
    vkb_wire_vkFreeCommandBuffers(device, commandPool, commandBufferCount, pCommandBuffers);
    vkb_device *dev = vkb_dev(device);
    pthread_mutex_lock(&dev->lock);
    vkb_cmdpool *p = pool_get(dev, commandPool, 0);
    for (uint32_t i = 0; i < commandBufferCount; i++) {
        vkb_cmdbuf *cb = vkb_cb(pCommandBuffers[i]);
        if (!cb) continue;
        if (p) {
            if (cb->pool_prev) cb->pool_prev->pool_next = cb->pool_next;
            else if (p->head == cb) p->head = cb->pool_next;
            if (cb->pool_next) cb->pool_next->pool_prev = cb->pool_prev;
        }
        cmdbuf_free(cb);
    }
    pthread_mutex_unlock(&dev->lock);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkDestroyCommandPool(VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks *pAllocator)
{
    if (!commandPool) return;
    vkb_wire_vkDestroyCommandPool(device, commandPool, pAllocator);
    vkb_device *dev = vkb_dev(device);
    pthread_mutex_lock(&dev->lock);
    vkb_cmdpool *p = vkb_map_remove(&dev->pools, (uint64_t)commandPool);
    pthread_mutex_unlock(&dev->lock);
    if (p) vkb_cmdpool_free(p);
}

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkResetCommandPool(VkDevice device, VkCommandPool commandPool, VkCommandPoolResetFlags flags)
{
    VkResult r = vkb_wire_vkResetCommandPool(device, commandPool, flags);
    vkb_device *dev = vkb_dev(device);
    pthread_mutex_lock(&dev->lock);
    vkb_cmdpool *p = pool_get(dev, commandPool, 0);
    for (vkb_cmdbuf *cb = p ? p->head : NULL; cb; cb = cb->pool_next) {
        stream_reset(cb);
        vkb_query_cb_clear(cb);
        vkb_sm_cb_clear(cb);
    }
    pthread_mutex_unlock(&dev->lock);
    return r;
}

/* ------------------------------------------------------------------ recording */

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkBeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo)
{
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    stream_reset(cb);
    vkb_query_cb_clear(cb);
    vkb_sm_cb_clear(cb);
    vkb_qvis_cb_begin(cb);
    vkb_bs_begin(cb);
    cb->rendering_suspends = 0; /* a reused command buffer: its last recording's rendering is not this one's */
    cb->hud_tap = 0;            /* hudtap.c: a tap label belongs to one recording */
    cb->recording = 1;
    cb->spec = 0;
    VkCommandBufferBeginInfo plain;
    if (pBeginInfo && (pBeginInfo->flags & VKB_CB_USAGE_SPECULATIVE)) { /* our own bit: the server and the driver never see it */
        plain = *pBeginInfo;
        plain.flags &= ~(VkCommandBufferUsageFlags)VKB_CB_USAGE_SPECULATIVE;
        pBeginInfo = &plain;
        cb->spec = cb->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY; /* a secondary is named by vkCmdExecuteCommands, not by a submit */
    }
    vkb_enc *e = vkb_cmd_record_begin(commandBuffer, VKB_CMD_vkBeginCommandBuffer);
    vkb_enc_u64(e, cb->obj.remote);
    tls_encoding = cb;
    /* As the generated decoder reads a pointer parameter: present flag, count, elements. Without
     * the count the server decoded garbage (RADV shrugged; Mali crashed in vkBeginCommandBuffer).
     * VKBRIDGE_TEST_BEGIN_NOCOUNT=1 (host tests only, begin_encoding_test.sh) leaves it out again,
     * as the bridge copy of 2026-10-10 did, to check that the server refuses such a begin. */
    static int nocount = -1;
    if (nocount < 0) nocount = getenv("VKBRIDGE_TEST_BEGIN_NOCOUNT") && atoi(getenv("VKBRIDGE_TEST_BEGIN_NOCOUNT")) == 1;
    vkb_enc_u8(e, pBeginInfo != NULL);
    if (pBeginInfo) {
        if (!nocount) vkb_enc_u32(e, 1);
        vkb_enc_VkCommandBufferBeginInfo(e, pBeginInfo);
    }
    tls_encoding = NULL;
    vkb_cmd_record_end(commandBuffer);
    return cb->broken ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
}

/* an ended recording to the server */
static VkResult stream_send(vkb_cmdbuf *cb)
{
    vkb_call c;
    vkb_call_begin(&c, VKB_CMD_vkEndCommandBuffer, cb->obj.table);
    vkb_enc_u64(&c.e, cb->obj.remote);
    vkb_enc_blob(&c.e, cb->stream.buf ? cb->stream.buf : (const void *)"", cb->stream.len);
    VkResult r = VK_ERROR_DEVICE_LOST;
    if (vkb_async_results()) {
        /* Replayed on the server while the app goes on; ordered before its submit. */
        r = vkb_call_exec_async(&c) ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
    } else if (vkb_call_exec(&c)) {
        r = (VkResult)vkb_dec_u32(&c.d);
        vkb_call_end(&c);
    }
    spec_let_go(cb, 1);
    stream_reset(cb);
    return vkb_note_lost("vkEndCommandBuffer", r);
}

void vkb_cb_submit(VkCommandBuffer commandBuffer)
{
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    if (!cb || !cb->spec) return;
    if (cb->held) stream_send(cb);
}

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkEndCommandBuffer(VkCommandBuffer commandBuffer)
{
    vkb_cmdbuf *cb = vkb_cb(commandBuffer);
    if (!cb->recording) return VK_SUCCESS;
    vkb_query_cb_end(cb);
    vkb_sm_cb_end(cb);
    vkb_qvis_cb_end(cb);
    cb->recording = 0;
    if (cb->broken || cb->stream.oom) {
        VKB_ERR("command buffer could not be recorded (out of memory)");
        stream_reset(cb);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (cb->spec && spec_keep(cb)) return VK_SUCCESS;
    return stream_send(cb);
}

VKAPI_ATTR VkResult VKAPI_CALL vkb_ep_vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkCommandBufferResetFlags flags)
{
    stream_reset(vkb_cb(commandBuffer));
    vkb_query_cb_clear(vkb_cb(commandBuffer));
    vkb_sm_cb_clear(vkb_cb(commandBuffer));
    return vkb_wire_vkResetCommandBuffer(commandBuffer, flags);
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdExecuteCommands(VkCommandBuffer commandBuffer, uint32_t commandBufferCount,
                                                       const VkCommandBuffer *pCommandBuffers)
{
    vkb_wire_vkCmdExecuteCommands(commandBuffer, commandBufferCount, pCommandBuffers);
    for (uint32_t i = 0; i < commandBufferCount; i++)
        if (pCommandBuffers[i]) {
            vkb_query_cb_execute(vkb_cb(commandBuffer), vkb_cb(pCommandBuffers[i]));
            vkb_sm_cb_execute(vkb_cb(commandBuffer), vkb_cb(pCommandBuffers[i]));
            vkb_qvis_cb_execute(vkb_cb(commandBuffer), vkb_cb(pCommandBuffers[i]));
        }
}

/* Debug labels never reach the driver. */
VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdBeginDebugUtilsLabelEXT(VkCommandBuffer commandBuffer, const VkDebugUtilsLabelEXT *pLabelInfo)
{
    (void)commandBuffer;
    (void)pLabelInfo;
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdEndDebugUtilsLabelEXT(VkCommandBuffer commandBuffer)
{
    (void)commandBuffer;
}

VKAPI_ATTR void VKAPI_CALL vkb_ep_vkCmdInsertDebugUtilsLabelEXT(VkCommandBuffer commandBuffer, const VkDebugUtilsLabelEXT *pLabelInfo)
{
    vkb_hudtap_label(commandBuffer, pLabelInfo); /* hudtap.c: vkd3d's HUD-tap label only, when the server takes it; else nothing */
}
