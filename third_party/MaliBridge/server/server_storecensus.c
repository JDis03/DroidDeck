/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Dead store census (VKBRIDGE_STORE_CENSUS=1 at the device's start; off by default, log only: every call goes on unchanged).
 * A tiler writes each attachment with storeOp STORE back to memory at the end of its rendering. How many of those bytes does
 * nothing read before they are overwritten? Counted as DEAD only where this command buffer itself shows it: after the store,
 * the same mip and layers of the image are
 *   cleared   begun again by a rendering with loadOp CLEAR or DONT_CARE over an area and layers holding the store's, or
 *   dropped   named by an image barrier from oldLayout UNDEFINED,
 * and in between the image never left an attachment-only layout. In such a layout no shader, copy or input attachment can
 * read it, so draws and dispatches in between do not matter. Everything else is a read or not provable, by first reason:
 *   left      a barrier took it out of the attachment-only layouts     loaded    a rendering began with LOAD or NONE on it
 *   general   it was rendered in GENERAL, a feedback-loop, a read-only layout (may be sampled at any time)
 *   partial   the clear, the UNDEFINED barrier or another view covers only part of it, or a resolve writes to it
 *   other     a legacy render pass, secondaries, an event wait, or more waiting stores than PEND
 *   end       the command buffer ended first: UNKNOWN here (dead + end = the most an elision could ever find)
 * A part that SUSPENDS stores nothing, one that RESUMES loads nothing. Bytes are nominal (area x layers x samples x texel, no
 * AFBC). Dead bytes of images whose memory another image overlaps are also told apart ('aliased'). Barriers of vkCmdPipelineBarrier(2).
 * Lines: one at the device's start, every 10 s while it stores, the totals when the device goes.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { W_CLEAR, W_DROP, W_LEFT, W_LOAD, W_GENERAL, W_PARTIAL, W_OTHER, W_END, W_N };
static const char *const w_name[W_N] = {"cleared", "dropped", "left", "loaded", "general", "partial", "other", "end"};

#define BUCKETS 4096
typedef struct img_rec {
    struct img_rec *next;
    VkImage h;
    VkDeviceMemory mem;
    VkDeviceSize off, size;
    uint32_t mips, layers, samples, target;
    int alias;
} img_rec;
typedef struct view_rec {
    struct view_rec *next;
    VkImageView h;
    VkImage img;
    VkFormat fmt;
    uint32_t mip, layer, layers, samples, d3;
    int alias;
} view_rec;

#define SHAPES 8
typedef struct shape {
    VkFormat fmt;
    uint32_t w, h, n;
    uint64_t by;
} shape;

typedef struct cen {
    int on;
    vkb_srv_table *t;
    pthread_mutex_t lk;
    img_rec *imgs[BUCKETS];
    view_rec *views[BUCKETS];
    uint64_t n[W_N], by[W_N], alias_by, load_n, load_by, stores, store_by, unknown_view, cbs;
    uint64_t said_by;
    int64_t said_ms;
    shape top[SHAPES];
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkBindImageMemory bind;
    PFN_vkBindImageMemory2 bind2;
    PFN_vkCreateImageView create_view;
    PFN_vkDestroyImageView destroy_view;
    PFN_vkBeginCommandBuffer begin;
    PFN_vkEndCommandBuffer end;
    PFN_vkCmdBeginRendering rendering;
    PFN_vkCmdBeginRenderPass rp;
    PFN_vkCmdBeginRenderPass2 rp2;
    PFN_vkCmdPipelineBarrier bar;
    PFN_vkCmdPipelineBarrier2 bar2;
    PFN_vkCmdExecuteCommands exec;
    PFN_vkCmdWaitEvents ev;
    PFN_vkCmdWaitEvents2 ev2;
} cen;
static cen *cens[VKB_MAX_TABLES]; /* made at a device's start when on (a table of buckets each) */
static cen dummy;

static cen *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    cen *c = t && t->id < VKB_MAX_TABLES ? cens[t->id] : NULL;
    return c ? c : &dummy; /* never reached: the hooks are only in an armed device's table */
}

static uint32_t hash(uint64_t h)
{
    h ^= h >> 17;
    return (uint32_t)((h * 0x9e3779b97f4a7c15ull) >> 40) & (BUCKETS - 1);
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- images and views (under the lock) ---- */
static img_rec *img_of(cen *c, VkImage h)
{
    img_rec *r = c->imgs[hash((uint64_t)(uintptr_t)h)];
    while (r && r->h != h) r = r->next;
    return r;
}

static void img_gone(cen *c, VkImage h)
{
    for (img_rec **p = &c->imgs[hash((uint64_t)(uintptr_t)h)]; *p; p = &(*p)->next)
        if ((*p)->h == h) {
            img_rec *r = *p;
            *p = r->next;
            free(r);
            return;
        }
}

static void view_gone(cen *c, VkImageView h)
{
    for (view_rec **p = &c->views[hash((uint64_t)(uintptr_t)h)]; *p; p = &(*p)->next)
        if ((*p)->h == h) {
            view_rec *r = *p;
            *p = r->next;
            free(r);
            return;
        }
}

static int view_of(cen *c, VkImageView h, view_rec *out)
{
    pthread_mutex_lock(&c->lk);
    view_rec *r = c->views[hash((uint64_t)(uintptr_t)h)];
    while (r && r->h != h) r = r->next;
    if (r) {
        *out = *r;
        img_rec *i = img_of(c, r->img);
        if (i) out->alias = i->alias;
        else r = NULL;
    }
    pthread_mutex_unlock(&c->lk);
    return r != NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL sc_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *im)
{
    cen *c = cur();
    if (!c->create_image) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = c->create_image(d, ci, a, im);
    if (r != VK_SUCCESS || !ci || !im) return r;
    img_rec *n = calloc(1, sizeof(*n));
    if (!n) return r;
    n->h = *im, n->mips = ci->mipLevels, n->layers = ci->arrayLayers, n->samples = ci->samples;
    n->target = ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    if (ci->imageType == VK_IMAGE_TYPE_3D) n->layers = 0;
    pthread_mutex_lock(&c->lk);
    img_gone(c, *im);
    uint32_t b = hash((uint64_t)(uintptr_t)*im);
    n->next = c->imgs[b], c->imgs[b] = n;
    pthread_mutex_unlock(&c->lk);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL sc_DestroyImage(VkDevice d, VkImage im, const VkAllocationCallbacks *a)
{
    cen *c = cur();
    if (!c->destroy_image) return;
    pthread_mutex_lock(&c->lk);
    img_gone(c, im);
    pthread_mutex_unlock(&c->lk);
    c->destroy_image(d, im, a);
}

static void bound(cen *c, VkDevice d, VkImage im, VkDeviceMemory mem, VkDeviceSize off)
{
    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof(mr));
    if (!c->t->real.vkGetImageMemoryRequirements) return;
    pthread_mutex_lock(&c->lk);
    img_rec *t0 = img_of(c, im);
    int target = t0 && t0->target;
    pthread_mutex_unlock(&c->lk);
    if (!target) return; /* only attachments' bytes are counted: a texture's bind needs no overlap scan (the scan is over every image) */
    c->t->real.vkGetImageMemoryRequirements(d, im, &mr);
    pthread_mutex_lock(&c->lk);
    img_rec *r = img_of(c, im);
    if (r) {
        r->mem = mem, r->off = off, r->size = mr.size;
        for (uint32_t b = 0; b < BUCKETS; b++)
            for (img_rec *o = c->imgs[b]; o; o = o->next)
                if (o != r && o->mem == mem && mem && o->off < off + mr.size && off < o->off + o->size) o->alias = r->alias = 1;
    }
    pthread_mutex_unlock(&c->lk);
}

static VKAPI_ATTR VkResult VKAPI_CALL sc_BindImageMemory(VkDevice d, VkImage im, VkDeviceMemory mem, VkDeviceSize off)
{
    cen *c = cur();
    if (!c->bind) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = c->bind(d, im, mem, off);
    if (r == VK_SUCCESS) bound(c, d, im, mem, off);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL sc_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *bi)
{
    cen *c = cur();
    if (!c->bind2) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = c->bind2(d, n, bi);
    for (uint32_t i = 0; r == VK_SUCCESS && i < n; i++)
        if (bi[i].memory) bound(c, d, bi[i].image, bi[i].memory, bi[i].memoryOffset);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL sc_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *v)
{
    cen *c = cur();
    if (!c->create_view) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = c->create_view(d, ci, a, v);
    if (r != VK_SUCCESS || !ci || !v) return r;
    view_rec *n = calloc(1, sizeof(*n));
    if (!n) return r;
    n->h = *v, n->img = ci->image, n->fmt = ci->format;
    n->mip = ci->subresourceRange.baseMipLevel, n->layer = ci->subresourceRange.baseArrayLayer;
    pthread_mutex_lock(&c->lk);
    img_rec *i = img_of(c, ci->image);
    if (i && i->target) {
        n->samples = i->samples;
        n->d3 = !i->layers;
        n->layers = ci->subresourceRange.layerCount;
        if (n->layers == VK_REMAINING_ARRAY_LAYERS) n->layers = i->layers > n->layer ? i->layers - n->layer : 1;
        view_gone(c, *v);
        uint32_t b = hash((uint64_t)(uintptr_t)*v);
        n->next = c->views[b], c->views[b] = n;
        n = NULL;
    } else
        view_gone(c, *v); /* a reused handle */
    pthread_mutex_unlock(&c->lk);
    free(n);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL sc_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{
    cen *c = cur();
    if (!c->destroy_view) return;
    pthread_mutex_lock(&c->lk);
    view_gone(c, v);
    pthread_mutex_unlock(&c->lk);
    c->destroy_view(d, v, a);
}

/* ---- one recording: a stream is replayed whole on one thread ---- */
#define PEND 96
typedef struct pend {
    VkImage img;
    uint32_t mip, layer, layers; /* what it stored */
    VkImageAspectFlags asp;
    VkRect2D area;
    uint64_t by;
    VkFormat fmt;
    int alias, d3;
} pend;
static __thread struct {
    VkCommandBuffer cb;
    cen *c;
    uint32_t n;
    pend p[PEND];
} rec;

static uint32_t texel(VkFormat f, VkImageAspectFlags asp)
{
    if (asp == VK_IMAGE_ASPECT_STENCIL_BIT) return 1;
    switch (f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_D16_UNORM_S8_UINT: return 2;
    case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D24_UNORM_S8_UINT: return 4;
    default: break;
    }
    if (f <= VK_FORMAT_R4G4_UNORM_PACK8) return 1;
    if (f <= VK_FORMAT_A1R5G5B5_UNORM_PACK16) return 2;
    if (f <= VK_FORMAT_R8_SRGB) return 1;
    if (f <= VK_FORMAT_R8G8_SRGB) return 2;
    if (f <= VK_FORMAT_B8G8R8_SRGB) return 3;
    if (f <= VK_FORMAT_A2B10G10R10_SINT_PACK32) return 4;
    if (f <= VK_FORMAT_R16_SFLOAT) return 2;
    if (f <= VK_FORMAT_R16G16_SFLOAT) return 4;
    if (f <= VK_FORMAT_R16G16B16_SFLOAT) return 6;
    if (f <= VK_FORMAT_R16G16B16A16_SFLOAT) return 8;
    if (f <= VK_FORMAT_R32_SFLOAT) return 4;
    if (f <= VK_FORMAT_R32G32_SFLOAT) return 8;
    if (f <= VK_FORMAT_R32G32B32_SFLOAT) return 12;
    if (f <= VK_FORMAT_R32G32B32A32_SFLOAT) return 16;
    return 4; /* B10G11R11, E5B9G9R9 */
}

static int att_only(VkImageLayout l)
{
    return l == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL ||
           l == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL || l == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
}

static void settle(const pend *p, int why)
{
    cen *c = rec.c;
    __atomic_add_fetch(&c->n[why], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&c->by[why], p->by, __ATOMIC_RELAXED);
    if (why != W_CLEAR && why != W_DROP) return;
    if (p->alias) __atomic_add_fetch(&c->alias_by, p->by, __ATOMIC_RELAXED);
    pthread_mutex_lock(&c->lk);
    int k = 0;
    for (; k < SHAPES && c->top[k].n; k++)
        if (c->top[k].fmt == p->fmt && c->top[k].w == p->area.extent.width && c->top[k].h == p->area.extent.height) break;
    if (k < SHAPES) {
        c->top[k].fmt = p->fmt, c->top[k].w = p->area.extent.width, c->top[k].h = p->area.extent.height;
        c->top[k].n++, c->top[k].by += p->by;
    }
    pthread_mutex_unlock(&c->lk);
}

static void drop_at(uint32_t i, int why)
{
    settle(&rec.p[i], why);
    rec.p[i] = rec.p[--rec.n];
}

static void all(int why)
{
    while (rec.n) drop_at(rec.n - 1, why);
}

static int mine(VkCommandBuffer cb) { return cb && rec.cb == cb && rec.c; }

static void store(const pend *p, int provable)
{
    __atomic_add_fetch(&rec.c->stores, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rec.c->store_by, p->by, __ATOMIC_RELAXED);
    if (!provable) settle(p, W_GENERAL);
    else if (rec.n == PEND) settle(p, W_OTHER);
    else rec.p[rec.n++] = *p;
}

static void say(cen *c, const char *head)
{
    uint64_t by[W_N], n[W_N], sb = __atomic_load_n(&c->store_by, __ATOMIC_RELAXED);
    for (int k = 0; k < W_N; k++) by[k] = __atomic_load_n(&c->by[k], __ATOMIC_RELAXED), n[k] = __atomic_load_n(&c->n[k], __ATOMIC_RELAXED);
    uint64_t dead = by[W_CLEAR] + by[W_DROP];
    double s = sb ? 100.0 / (double)sb : 0;
    char b[900];
    int o = snprintf(b, sizeof(b), "store census: device %u (%s)%s: %llu stores %.0f MB, loads %llu %.0f MB, %llu command buffers; DEAD %.1f MB = %.2f %% "
                     "(aliased %.1f MB), dead + end %.2f %%;", c->t->id, c->t->proc ? c->t->proc->comm : "?", head,
                     (unsigned long long)__atomic_load_n(&c->stores, __ATOMIC_RELAXED), sb / 1e6,
                     (unsigned long long)__atomic_load_n(&c->load_n, __ATOMIC_RELAXED), __atomic_load_n(&c->load_by, __ATOMIC_RELAXED) / 1e6,
                     (unsigned long long)__atomic_load_n(&c->cbs, __ATOMIC_RELAXED), dead / 1e6, dead * s,
                     __atomic_load_n(&c->alias_by, __ATOMIC_RELAXED) / 1e6, (dead + by[W_END]) * s);
    for (int k = 0; k < W_N && o < (int)sizeof(b); k++)
        o += snprintf(b + o, sizeof(b) - o, " %s %llu/%.1f%%", w_name[k], (unsigned long long)n[k], by[k] * s);
    pthread_mutex_lock(&c->lk);
    for (int k = 0; k < SHAPES && c->top[k].n && o < (int)sizeof(b); k++)
        o += snprintf(b + o, sizeof(b) - o, "%s f%d %ux%u x%u %.1f MB", k ? "," : "; dead shapes:", c->top[k].fmt, c->top[k].w, c->top[k].h, c->top[k].n,
                      c->top[k].by / 1e6);
    pthread_mutex_unlock(&c->lk);
    if (c->unknown_view && o < (int)sizeof(b)) snprintf(b + o, sizeof(b) - o, "; %llu attachments of unknown views not counted", (unsigned long long)c->unknown_view);
    VKB_INFO("%s", b);
}

static VKAPI_ATTR VkResult VKAPI_CALL sc_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    cen *c = cur();
    if (!c->begin) return VK_ERROR_INITIALIZATION_FAILED;
    if (cb == vkb_srv_replay_cb) rec.cb = cb, rec.c = c, rec.n = 0; /* the program's recordings, not the bridge's own */
    return c->begin(cb, bi);
}

static VKAPI_ATTR VkResult VKAPI_CALL sc_EndCommandBuffer(VkCommandBuffer cb)
{
    cen *c = cur();
    if (!c->end) return VK_ERROR_INITIALIZATION_FAILED;
    if (mine(cb)) {
        all(W_END);
        rec.cb = VK_NULL_HANDLE;
        __atomic_add_fetch(&c->cbs, 1, __ATOMIC_RELAXED);
        int64_t t = now_ms(), was = __atomic_load_n(&c->said_ms, __ATOMIC_RELAXED);
        if (t - was >= 10000 && c->store_by != c->said_by && __atomic_compare_exchange_n(&c->said_ms, &was, t, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            c->said_by = c->store_by;
            say(c, "");
        }
    }
    return c->end(cb);
}

static int holds(VkRect2D a, VkRect2D b)
{
    return a.offset.x <= b.offset.x && a.offset.y <= b.offset.y && (int64_t)a.offset.x + a.extent.width >= (int64_t)b.offset.x + b.extent.width &&
           (int64_t)a.offset.y + a.extent.height >= (int64_t)b.offset.y + b.extent.height;
}

/* the layers a rendering touches of a view: [*l, *l + *n); 0 when the mask has holes */
static int span(const VkRenderingInfo *ri, const view_rec *v, uint32_t *l, uint32_t *n)
{
    *l = v->layer, *n = ri->viewMask ? (uint32_t)(32 - __builtin_clz(ri->viewMask)) : ri->layerCount;
    return !(ri->viewMask & (ri->viewMask + 1));
}

/* an attachment as its rendering begins: what waits on its subresource is settled */
static void att_begin(const VkRenderingInfo *ri, const VkRenderingAttachmentInfo *a, VkImageAspectFlags asp)
{
    view_rec v;
    if (!a || !a->imageView) return;
    if (!view_of(rec.c, a->imageView, &v)) {
        __atomic_add_fetch(&rec.c->unknown_view, 1, __ATOMIC_RELAXED);
        all(W_OTHER); /* any of them may be it */
        return;
    }
    uint32_t l, n;
    int whole = span(ri, &v, &l, &n), keeps = a->loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR && a->loadOp != VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    if (!(ri->flags & VK_RENDERING_RESUMING_BIT) && a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
        __atomic_add_fetch(&rec.c->load_n, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&rec.c->load_by, (uint64_t)ri->renderArea.extent.width * ri->renderArea.extent.height * n * v.samples * texel(v.fmt, asp), __ATOMIC_RELAXED);
    }
    for (uint32_t i = rec.n; i-- > 0;) {
        pend *p = &rec.p[i];
        if (p->img != v.img || p->mip != v.mip || !(p->asp & asp) || (!p->d3 && (l >= p->layer + p->layers || p->layer >= l + n))) continue;
        if (ri->flags & VK_RENDERING_RESUMING_BIT) drop_at(i, W_OTHER); /* a chain from elsewhere */
        else if (keeps) drop_at(i, W_LOAD);
        else if (whole && l <= p->layer && l + n >= p->layer + p->layers && holds(ri->renderArea, p->area)) drop_at(i, W_CLEAR);
        else drop_at(i, W_PARTIAL);
    }
    if (a->resolveMode != VK_RESOLVE_MODE_NONE && a->resolveImageView) {
        view_rec rv;
        int known = view_of(rec.c, a->resolveImageView, &rv);
        for (uint32_t i = rec.n; i-- > 0;)
            if (!known || rec.p[i].img == rv.img) drop_at(i, W_PARTIAL);
    }
}

static void att_store(const VkRenderingInfo *ri, const VkRenderingAttachmentInfo *a, VkImageAspectFlags asp)
{
    view_rec v;
    if (!a || !a->imageView || a->storeOp != VK_ATTACHMENT_STORE_OP_STORE || (ri->flags & VK_RENDERING_SUSPENDING_BIT)) return;
    if (!view_of(rec.c, a->imageView, &v)) return;
    pend p = {.img = v.img, .mip = v.mip, .asp = asp, .area = ri->renderArea, .fmt = v.fmt, .alias = v.alias, .d3 = (int)v.d3};
    int whole = span(ri, &v, &p.layer, &p.layers);
    uint32_t nl = ri->viewMask ? (uint32_t)__builtin_popcount(ri->viewMask) : ri->layerCount;
    p.by = (uint64_t)p.area.extent.width * p.area.extent.height * nl * v.samples * texel(v.fmt, asp);
    store(&p, att_only(a->imageLayout) && whole && !v.d3);
}

static VKAPI_ATTR void VKAPI_CALL sc_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    cen *c = cur();
    if (!c->rendering) return;
    if (ri && mine(cb)) {
        for (int k = 0; k < 2; k++) {
            void (*f)(const VkRenderingInfo *, const VkRenderingAttachmentInfo *, VkImageAspectFlags) = k ? att_store : att_begin;
            for (uint32_t i = 0; ri->pColorAttachments && i < ri->colorAttachmentCount; i++) f(ri, &ri->pColorAttachments[i], VK_IMAGE_ASPECT_COLOR_BIT);
            f(ri, ri->pDepthAttachment, VK_IMAGE_ASPECT_DEPTH_BIT);
            f(ri, ri->pStencilAttachment, VK_IMAGE_ASPECT_STENCIL_BIT);
        }
    }
    c->rendering(cb, ri);
}

static VKAPI_ATTR void VKAPI_CALL sc_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents s)
{
    cen *c = cur();
    if (!c->rp) return;
    if (mine(cb)) all(W_OTHER);
    c->rp(cb, bi, s);
}

static VKAPI_ATTR void VKAPI_CALL sc_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, const VkSubpassBeginInfo *s)
{
    cen *c = cur();
    if (!c->rp2) return;
    if (mine(cb)) all(W_OTHER);
    c->rp2(cb, bi, s);
}

static VKAPI_ATTR void VKAPI_CALL sc_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer *s)
{
    cen *c = cur();
    if (!c->exec) return;
    if (mine(cb)) all(W_OTHER);
    c->exec(cb, n, s);
}

static VKAPI_ATTR void VKAPI_CALL sc_CmdWaitEvents(VkCommandBuffer cb, uint32_t n, const VkEvent *e, VkPipelineStageFlags ss, VkPipelineStageFlags ds, uint32_t nm,
                                                   const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im)
{
    cen *c = cur();
    if (!c->ev) return;
    if (mine(cb) && ni) all(W_OTHER);
    c->ev(cb, n, e, ss, ds, nm, m, nb, b, ni, im);
}

static VKAPI_ATTR void VKAPI_CALL sc_CmdWaitEvents2(VkCommandBuffer cb, uint32_t n, const VkEvent *e, const VkDependencyInfo *di)
{
    cen *c = cur();
    if (!c->ev2) return;
    if (mine(cb)) all(W_OTHER);
    c->ev2(cb, n, e, di);
}

static void image_barrier(VkImage img, const VkImageSubresourceRange *r, VkImageLayout was, VkImageLayout now, uint32_t qs, uint32_t qd)
{
    if (was == now && att_only(now) && qs == qd) return;
    for (uint32_t i = rec.n; i-- > 0;) {
        pend *p = &rec.p[i];
        if (p->img != img || !(p->asp & r->aspectMask)) continue;
        uint64_t me = r->levelCount == VK_REMAINING_MIP_LEVELS ? UINT32_MAX : (uint64_t)r->baseMipLevel + r->levelCount;
        uint64_t le = r->layerCount == VK_REMAINING_ARRAY_LAYERS ? UINT32_MAX : (uint64_t)r->baseArrayLayer + r->layerCount;
        if (p->mip < r->baseMipLevel || p->mip >= me || p->layer >= le || p->layer + p->layers <= r->baseArrayLayer) continue;
        if (was == VK_IMAGE_LAYOUT_UNDEFINED) drop_at(i, p->layer >= r->baseArrayLayer && p->layer + p->layers <= le ? W_DROP : W_PARTIAL);
        else if (!att_only(was) || !att_only(now) || qs != qd) drop_at(i, W_LEFT);
    }
}

static VKAPI_ATTR void VKAPI_CALL sc_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags f, uint32_t nm,
                                                        const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                                                        const VkImageMemoryBarrier *im)
{
    cen *c = cur();
    if (!c->bar) return;
    if (mine(cb))
        for (uint32_t i = 0; i < ni; i++)
            image_barrier(im[i].image, &im[i].subresourceRange, im[i].oldLayout, im[i].newLayout, im[i].srcQueueFamilyIndex, im[i].dstQueueFamilyIndex);
    c->bar(cb, ss, ds, f, nm, m, nb, b, ni, im);
}

static VKAPI_ATTR void VKAPI_CALL sc_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *di)
{
    cen *c = cur();
    if (!c->bar2) return;
    if (mine(cb) && di)
        for (uint32_t i = 0; i < di->imageMemoryBarrierCount; i++) {
            const VkImageMemoryBarrier2 *b = &di->pImageMemoryBarriers[i];
            image_barrier(b->image, &b->subresourceRange, b->oldLayout, b->newLayout, b->srcQueueFamilyIndex, b->dstQueueFamilyIndex);
        }
    c->bar2(cb, di);
}

void vkb_storecensus_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    const char *e = vkb_srv_env("VKBRIDGE_STORE_CENSUS");
    if (!e || atoi(e) <= 0) return;
    cen *c = cens[t->id];
    if (!c && !(c = cens[t->id] = calloc(1, sizeof(*c)))) return;
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->lk, NULL);
    c->on = 1, c->t = t, c->said_ms = now_ms();
#define HOOK(vk, field, fn)                                             \
    do {                                                                \
        c->field = t->dt.vk;                                            \
        if (t->dt.vk) t->dt.vk = t->real.vk = fn;                       \
    } while (0)
    HOOK(vkCreateImage, create_image, sc_CreateImage);
    HOOK(vkDestroyImage, destroy_image, sc_DestroyImage);
    HOOK(vkBindImageMemory, bind, sc_BindImageMemory);
    HOOK(vkBindImageMemory2, bind2, sc_BindImageMemory2);
    HOOK(vkCreateImageView, create_view, sc_CreateImageView);
    HOOK(vkDestroyImageView, destroy_view, sc_DestroyImageView);
    HOOK(vkBeginCommandBuffer, begin, sc_BeginCommandBuffer);
    HOOK(vkEndCommandBuffer, end, sc_EndCommandBuffer);
    HOOK(vkCmdBeginRendering, rendering, sc_CmdBeginRendering);
    HOOK(vkCmdBeginRenderPass, rp, sc_CmdBeginRenderPass);
    HOOK(vkCmdBeginRenderPass2, rp2, sc_CmdBeginRenderPass2);
    HOOK(vkCmdPipelineBarrier, bar, sc_CmdPipelineBarrier);
    HOOK(vkCmdPipelineBarrier2, bar2, sc_CmdPipelineBarrier2);
    HOOK(vkCmdExecuteCommands, exec, sc_CmdExecuteCommands);
    HOOK(vkCmdWaitEvents, ev, sc_CmdWaitEvents);
    HOOK(vkCmdWaitEvents2, ev2, sc_CmdWaitEvents2);
#undef HOOK
    VKB_INFO("store census: device %u (%s): on, log only (VKBRIDGE_STORE_CENSUS=1)", t->id, t->proc ? t->proc->comm : "?");
}

void vkb_storecensus_device_destroy(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !cens[t->id] || !cens[t->id]->on) return;
    cen *c = cens[t->id];
    say(c, " gone");
    pthread_mutex_lock(&c->lk);
    for (uint32_t b = 0; b < BUCKETS; b++) {
        while (c->imgs[b]) { img_rec *r = c->imgs[b]; c->imgs[b] = r->next; free(r); }
        while (c->views[b]) { view_rec *r = c->views[b]; c->views[b] = r->next; free(r); }
    }
    pthread_mutex_unlock(&c->lk);
    c->on = 0;
}
