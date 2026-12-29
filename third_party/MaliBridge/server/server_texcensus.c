/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * Texture working-set census (VKBRIDGE_TEXCENSUS=1, off by default; a measurement, changes nothing).
 *
 * Why: on Mali the GPU's memory is the phone's RAM. A DXVK game keeps every texture it loaded resident whether a frame samples it or
 * not; low-memory phones are killed with hundreds of MB of textures the game has not touched for minutes. Before any paging idea
 * (keep a texture nobody sampled for a while compressed in RAM, bring it back at its next use) this counts how much of a game's
 * sampled-only texture memory a frame really reaches. A texture counts as used when a descriptor naming one of its views is written or
 * pushed, or sits in a set a command buffer binds (sets are followed by binding and element through their writes, template updates and
 * copies: a set written once and bound every frame keeps its images used). Binds count when recorded.
 *
 * What is followed, over the app's own images (installed over the TEXCOMPRESS layer, beneath nothing that renames them):
 *   vkCreateImage / vkDestroyImage (size from vkGetImageMemoryRequirements; sampled-only = SAMPLED without colour, depth, storage
 *   or input-attachment use), vkCreateImageView / vkDestroyImageView (view -> image), vkCreateDescriptorUpdateTemplate (the entries,
 *   for template updates), vkUpdateDescriptorSets, vkUpdateDescriptorSetWithTemplate, vkCmdPushDescriptorSet(WithTemplate) (uses), vkCmdBindDescriptorSets(2) (uses of
 *   the bound sets' images),
 *   vkCmdCopyBufferToImage(2), vkCmdCopyImage(2), vkCmdBlitImage(2), vkCmdClearColorImage (writes into the image).
 * Every VKBRIDGE_TEXCENSUS_PERIOD_S seconds (default 10) per device one line:
 *   'texcensus 10 s: sampled-only N images X MB | used last 10 s A MB (a) | last 60 s B MB (b) = P % | idle 60 s C MB (c), never used
 *    D MB (d) | written last 60 s E MB (e) | targets/storage F MB (f) | uses w (template t, push p), unknown views u'
 * and the three biggest images idle for 60 s: 'texcensus idle: WxH fmt F, M MB, idle S s, used U times'.
 * Cost when on: a mutex and a hash lookup per descriptor written; off: nothing installed.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TX_BUCKETS 16384
#define TX_TMPL_ENTRIES 64

typedef struct tx_img {
    VkImage i;
    uint64_t bytes;
    uint32_t w, h, fmt, usage, flags, tiling;
    uint8_t external; /* made for external memory (dma-buf, AHB, Win32 shared) */
    double made, used, written;
    uint32_t nused;
    uint8_t sampled_only;
    struct tx_img *next;
} tx_img;

typedef struct tx_view {
    VkImageView v;
    VkImage i;
    struct tx_view *next;
} tx_view;

/* a descriptor set's image views by (binding, element), from its writes: a bind of the set is a use of them */
typedef struct tx_sent {
    uint32_t b, e;
    VkImageView v;
} tx_sent;

typedef struct tx_set {
    VkDescriptorSet s;
    uint32_t n, cap;
    tx_sent *ent;
    struct tx_set *next;
} tx_set;

typedef struct tx_tmpl {
    VkDescriptorUpdateTemplate t;
    uint32_t n;
    VkDescriptorUpdateTemplateEntry e[TX_TMPL_ENTRIES];
    struct tx_tmpl *next;
} tx_tmpl;

typedef struct tx_dev {
    vkb_srv_table *t;
    pthread_mutex_t lock;
    tx_img *imgs[TX_BUCKETS];
    tx_view *views[TX_BUCKETS];
    tx_tmpl *tmpls[256];
    tx_set *sets[TX_BUCKETS];
    double period, last_line;
    uint64_t elig_min; /* phase-1 eligibility: at least this many bytes (VKBRIDGE_TEXCENSUS_ELIG_MIN_KB, default 1024) */
    uint64_t n_uses, n_tmpl, n_push, n_unknown, n_binds, n_bind_uses;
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
    PFN_vkCmdPushDescriptorSetWithTemplate push_tmpl;
    PFN_vkCmdBindDescriptorSets bind;
    PFN_vkCmdBindDescriptorSets2 bind2;
    PFN_vkCmdCopyBufferToImage cp_b2i;
    PFN_vkCmdCopyBufferToImage2 cp_b2i2;
    PFN_vkCmdCopyImage cp_i2i;
    PFN_vkCmdCopyImage2 cp_i2i2;
    PFN_vkCmdBlitImage blit;
    PFN_vkCmdBlitImage2 blit2;
    PFN_vkCmdClearColorImage clear;
} tx_dev;

static tx_dev *devs[4096];
static tx_dev *last_dev;

static double tx_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static tx_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    tx_dev *u = t && t->id < 4096 ? devs[t->id] : NULL;
    return u ? u : __atomic_load_n(&last_dev, __ATOMIC_ACQUIRE);
}

static unsigned hk(uint64_t k)
{
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdull;
    k ^= k >> 33;
    return (unsigned)(k % TX_BUCKETS);
}

/* lock held */
static tx_img *img_get(tx_dev *u, VkImage i)
{
    for (tx_img *m = u->imgs[hk((uint64_t)(uintptr_t)i)]; m; m = m->next)
        if (m->i == i) return m;
    return NULL;
}

/* lock held: the image a view was made on, NULL when the view is not known */
static tx_img *view_img(tx_dev *u, VkImageView v)
{
    for (tx_view *w = u->views[hk((uint64_t)(uintptr_t)v)]; w; w = w->next)
        if (w->v == v) return img_get(u, w->i);
    return NULL;
}

static void line(tx_dev *u, double now);

/* lock held */
static void use_view(tx_dev *u, VkImageView v, double now)
{
    if (!v) return;
    tx_img *m = view_img(u, v);
    if (!m) {
        u->n_unknown++;
        return;
    }
    m->used = now, m->nused++;
    u->n_uses++;
}

static void written(VkImage i)
{
    tx_dev *u = cur();
    if (!u || !i) return;
    double now = tx_now();
    pthread_mutex_lock(&u->lock);
    tx_img *m = img_get(u, i);
    if (m) m->written = now;
    pthread_mutex_unlock(&u->lock);
}

/* lock held */
static tx_set *set_get(tx_dev *u, VkDescriptorSet s, int make)
{
    unsigned b = hk((uint64_t)(uintptr_t)s);
    tx_set *x = u->sets[b];
    while (x && x->s != s) x = x->next;
    if (!x && make && (x = calloc(1, sizeof(*x))) != NULL) x->s = s, x->next = u->sets[b], u->sets[b] = x;
    return x;
}

/* lock held: the set's (binding, element) now holds view v (VK_NULL_HANDLE: no image there) */
static void set_note(tx_dev *u, VkDescriptorSet s, uint32_t b, uint32_t e, VkImageView v)
{
    if (!s) return;
    tx_set *x = set_get(u, s, v != VK_NULL_HANDLE);
    if (!x) return;
    for (uint32_t i = 0; i < x->n; i++)
        if (x->ent[i].b == b && x->ent[i].e == e) {
            x->ent[i].v = v;
            return;
        }
    if (!v) return;
    if (x->n == x->cap) {
        uint32_t c = x->cap ? 2 * x->cap : 8;
        tx_sent *ne = realloc(x->ent, c * sizeof(*ne));
        if (!ne) return;
        x->ent = ne, x->cap = c;
    }
    x->ent[x->n++] = (tx_sent){b, e, v};
}

/* lock held: a bind of set s = a use of every image its writes put there */
static void set_use(tx_dev *u, VkDescriptorSet s, double now)
{
    tx_set *x = s ? set_get(u, s, 0) : NULL;
    u->n_binds++;
    for (uint32_t i = 0; x && i < x->n; i++)
        if (x->ent[i].v) {
            uint64_t before = u->n_uses;
            use_view(u, x->ent[i].v, now);
            u->n_bind_uses += u->n_uses - before;
        }
}

static int image_type(VkDescriptorType t)
{
    return t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
           t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

/* lock held */
static void use_writes(tx_dev *u, uint32_t n, const VkWriteDescriptorSet *w, double now)
{
    for (uint32_t i = 0; w && i < n; i++)
        if (image_type(w[i].descriptorType) && w[i].pImageInfo)
            for (uint32_t k = 0; k < w[i].descriptorCount; k++) {
                use_view(u, w[i].pImageInfo[k].imageView, now);
                set_note(u, w[i].dstSet, w[i].dstBinding, w[i].dstArrayElement + k, w[i].pImageInfo[k].imageView);
            }
        else if (w[i].dstSet)
            for (uint32_t k = 0; k < w[i].descriptorCount; k++) set_note(u, w[i].dstSet, w[i].dstBinding, w[i].dstArrayElement + k, VK_NULL_HANDLE);
}

/* lock held */
static void use_template(tx_dev *u, VkDescriptorUpdateTemplate t, VkDescriptorSet set, const void *data, double now)
{
    if (!data) return;
    tx_tmpl *p = u->tmpls[hk((uint64_t)(uintptr_t)t) & 255];
    while (p && p->t != t) p = p->next;
    if (!p) return;
    for (uint32_t i = 0; i < p->n; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &p->e[i];
        if (!image_type(e->descriptorType)) continue;
        for (uint32_t k = 0; k < e->descriptorCount; k++) {
            const VkDescriptorImageInfo *ii = (const VkDescriptorImageInfo *)((const char *)data + e->offset + (size_t)k * e->stride);
            use_view(u, ii->imageView, now);
            set_note(u, set, e->dstBinding, e->dstArrayElement + k, ii->imageView);
        }
    }
}

static void maybe_line(tx_dev *u, double now)
{
    if (now - u->last_line >= u->period) {
        u->last_line = now;
        line(u, now);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL tx_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    tx_dev *u = cur();
    /* the app's create info as it came: the BC emulation beneath rewrites the one it is handed (format, usage) */
    VkImageCreateInfo app = ci ? *ci : (VkImageCreateInfo){0};
    VkResult r = u->create_img(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    ci = &app;
    VkMemoryRequirements mr = {0};
    if (u->reqs) u->reqs(d, *out, &mr);
    tx_img *m = calloc(1, sizeof(*m));
    if (!m) return r;
    const VkImageUsageFlags rw = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                 VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    m->i = *out, m->bytes = mr.size, m->w = ci->extent.width, m->h = ci->extent.height, m->fmt = (uint32_t)ci->format, m->usage = ci->usage;
    m->sampled_only = (ci->usage & VK_IMAGE_USAGE_SAMPLED_BIT) && !(ci->usage & rw);
    m->flags = ci->flags, m->tiling = (uint32_t)ci->tiling;
    for (const VkBaseInStructure *q = ci->pNext; q; q = q->pNext) m->external |= q->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    m->made = tx_now();
    pthread_mutex_lock(&u->lock);
    unsigned b = hk((uint64_t)(uintptr_t)*out);
    m->next = u->imgs[b], u->imgs[b] = m;
    pthread_mutex_unlock(&u->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tx_DestroyImage(VkDevice d, VkImage x, const VkAllocationCallbacks *a)
{
    tx_dev *u = cur();
    if (x) {
        pthread_mutex_lock(&u->lock);
        tx_img **pp = &u->imgs[hk((uint64_t)(uintptr_t)x)];
        while (*pp && (*pp)->i != x) pp = &(*pp)->next;
        if (*pp) {
            tx_img *m = *pp;
            *pp = m->next;
            free(m);
        }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_img(d, x, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL tx_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    tx_dev *u = cur();
    VkResult r = u->create_view(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    pthread_mutex_lock(&u->lock);
    unsigned b = hk((uint64_t)(uintptr_t)*out);
    tx_view *w = u->views[b];
    while (w && w->v != *out) w = w->next;
    if (!w && (w = calloc(1, sizeof(*w))) != NULL) w->v = *out, w->next = u->views[b], u->views[b] = w;
    if (w) w->i = ci->image;
    pthread_mutex_unlock(&u->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tx_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{
    tx_dev *u = cur();
    if (v) {
        pthread_mutex_lock(&u->lock);
        tx_view **pp = &u->views[hk((uint64_t)(uintptr_t)v)];
        while (*pp && (*pp)->v != v) pp = &(*pp)->next;
        if (*pp) {
            tx_view *w = *pp;
            *pp = w->next;
            free(w);
        }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_view(d, v, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL tx_CreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                        const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
    tx_dev *u = cur();
    VkResult r = u->create_tmpl(d, ci, a, out);
    if (r != VK_SUCCESS || !ci || !out || !*out) return r;
    tx_tmpl *p = calloc(1, sizeof(*p));
    if (!p) return r;
    p->t = *out;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount && p->n < TX_TMPL_ENTRIES; i++)
        if (image_type(ci->pDescriptorUpdateEntries[i].descriptorType)) p->e[p->n++] = ci->pDescriptorUpdateEntries[i];
    pthread_mutex_lock(&u->lock);
    unsigned b = hk((uint64_t)(uintptr_t)*out) & 255;
    p->next = u->tmpls[b], u->tmpls[b] = p;
    pthread_mutex_unlock(&u->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL tx_DestroyDescriptorUpdateTemplate(VkDevice d, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks *a)
{
    tx_dev *u = cur();
    if (t) {
        pthread_mutex_lock(&u->lock);
        tx_tmpl **pp = &u->tmpls[hk((uint64_t)(uintptr_t)t) & 255];
        while (*pp && (*pp)->t != t) pp = &(*pp)->next;
        if (*pp) {
            tx_tmpl *p = *pp;
            *pp = p->next;
            free(p);
        }
        pthread_mutex_unlock(&u->lock);
    }
    u->destroy_tmpl(d, t, a);
}

static VKAPI_ATTR void VKAPI_CALL tx_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                          const VkCopyDescriptorSet *cp)
{
    tx_dev *u = cur();
    double now = tx_now();
    pthread_mutex_lock(&u->lock);
    use_writes(u, nw, w, now);
    for (uint32_t i = 0; cp && i < nc; i++) { /* a copy moves the source's views (an element not known: no image) */
        tx_set *src = set_get(u, cp[i].srcSet, 0);
        for (uint32_t k = 0; k < cp[i].descriptorCount; k++) {
            VkImageView v = VK_NULL_HANDLE;
            for (uint32_t j = 0; src && j < src->n; j++)
                if (src->ent[j].b == cp[i].srcBinding && src->ent[j].e == cp[i].srcArrayElement + k) v = src->ent[j].v;
            set_note(u, cp[i].dstSet, cp[i].dstBinding, cp[i].dstArrayElement + k, v);
        }
    }
    maybe_line(u, now);
    pthread_mutex_unlock(&u->lock);
    u->upd(d, nw, w, nc, cp);
}

static VKAPI_ATTR void VKAPI_CALL tx_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void *data)
{
    tx_dev *u = cur();
    double now = tx_now();
    pthread_mutex_lock(&u->lock);
    u->n_tmpl++;
    use_template(u, t, s, data, now);
    maybe_line(u, now);
    pthread_mutex_unlock(&u->lock);
    u->upd_tmpl(d, s, t, data);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n,
                                                          const VkWriteDescriptorSet *w)
{
    tx_dev *u = cur();
    double now = tx_now();
    pthread_mutex_lock(&u->lock);
    u->n_push++;
    use_writes(u, n, w, now);
    maybe_line(u, now);
    pthread_mutex_unlock(&u->lock);
    u->push(cb, bp, l, set, n, w);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout l,
                                                                      uint32_t set, const void *data)
{
    tx_dev *u = cur();
    double now = tx_now();
    pthread_mutex_lock(&u->lock);
    u->n_push++;
    use_template(u, t, VK_NULL_HANDLE, data, now);
    maybe_line(u, now);
    pthread_mutex_unlock(&u->lock);
    u->push_tmpl(cb, t, l, set, data);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first,
                                                           uint32_t n, const VkDescriptorSet *sets, uint32_t nd, const uint32_t *dyn)
{
    tx_dev *u = cur();
    double now = tx_now();
    pthread_mutex_lock(&u->lock);
    for (uint32_t i = 0; sets && i < n; i++) set_use(u, sets[i], now);
    maybe_line(u, now);
    pthread_mutex_unlock(&u->lock);
    u->bind(cb, bp, l, first, n, sets, nd, dyn);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *bi)
{
    tx_dev *u = cur();
    double now = tx_now();
    pthread_mutex_lock(&u->lock);
    for (uint32_t i = 0; bi && bi->pDescriptorSets && i < bi->descriptorSetCount; i++) set_use(u, bi->pDescriptorSets[i], now);
    maybe_line(u, now);
    pthread_mutex_unlock(&u->lock);
    u->bind2(cb, bi);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n,
                                                          const VkBufferImageCopy *r)
{
    written(i);
    cur()->cp_b2i(cb, b, i, l, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdCopyBufferToImage2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *ci)
{
    if (ci) written(ci->dstImage);
    cur()->cp_b2i2(cb, ci);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdCopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                  const VkImageCopy *r)
{
    written(dst);
    cur()->cp_i2i(cb, s, sl, dst, dl, n, r);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2 *ci)
{
    if (ci) written(ci->dstImage);
    cur()->cp_i2i2(cb, ci);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdBlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                  const VkImageBlit *r, VkFilter f)
{
    written(dst);
    cur()->blit(cb, s, sl, dst, dl, n, r, f);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2 *ci)
{
    if (ci) written(ci->dstImage);
    cur()->blit2(cb, ci);
}

static VKAPI_ATTR void VKAPI_CALL tx_CmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n,
                                                        const VkImageSubresourceRange *r)
{
    written(i);
    cur()->clear(cb, i, l, c, n, r);
}

#define MB(x) ((double)(x) / 1048576.0)

/* BC1-7 (131-146): emulated on Mali (the BC layer's own driver image), so TEXPAGE phase 1 leaves them out */
static int is_bc(uint32_t f) { return f >= 131 && f <= 146; }

/* TEXPAGE phase 1 ( sec 5): a native-format optimal image with no aliasing, sparse or external memory, big enough */
static int phase1_ok(const tx_dev *u, const tx_img *m)
{
    const VkImageCreateFlags no = VK_IMAGE_CREATE_ALIAS_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                                  VK_IMAGE_CREATE_SPARSE_ALIASED_BIT | VK_IMAGE_CREATE_DISJOINT_BIT;
    return m->sampled_only && !is_bc(m->fmt) && m->tiling == VK_IMAGE_TILING_OPTIMAL && !(m->flags & no) && !m->external && m->bytes >= u->elig_min;
}

/* lock held */
static void line(tx_dev *u, double now)
{
    const double p = u->period, win = 6 * u->period;
    uint64_t so = 0, a = 0, b = 0, c = 0, dn = 0, e = 0, f = 0;
    unsigned nso = 0, na = 0, nb = 0, nc = 0, nd = 0, ne = 0, nf = 0;
    tx_img *top[3] = {0};
    uint64_t idle_nat = 0, idle_bc = 0, hist[5] = {0}, elig = 0;
    unsigned n_idle_nat = 0, n_idle_bc = 0, nhist[5] = {0}, n_elig = 0;
    for (unsigned k = 0; k < TX_BUCKETS; k++)
        for (tx_img *m = u->imgs[k]; m; m = m->next) {
            if (!m->sampled_only) {
                if (m->usage & VK_IMAGE_USAGE_SAMPLED_BIT || m->usage & VK_IMAGE_USAGE_STORAGE_BIT) f += m->bytes, nf++;
                continue;
            }
            so += m->bytes, nso++;
            if (m->nused && now - m->used <= p) a += m->bytes, na++;
            if (m->nused && now - m->used <= win) b += m->bytes, nb++;
            else if (now - m->made > win) {
                c += m->bytes, nc++;
                if (is_bc(m->fmt)) idle_bc += m->bytes, n_idle_bc++;
                else idle_nat += m->bytes, n_idle_nat++;
                int hb = m->bytes < (256u << 10) ? 0 : m->bytes < (1u << 20) ? 1 : m->bytes < (4u << 20) ? 2 : m->bytes < (16u << 20) ? 3 : 4;
                hist[hb] += m->bytes, nhist[hb]++;
                if (phase1_ok(u, m)) elig += m->bytes, n_elig++;
                if (!m->nused) dn += m->bytes, nd++;
                for (int t = 0; t < 3; t++)
                    if (!top[t] || m->bytes > top[t]->bytes) {
                        for (int s = 2; s > t; s--) top[s] = top[s - 1];
                        top[t] = m;
                        break;
                    }
            }
            if (m->written > 0 && now - m->written <= win) e += m->bytes, ne++;
        }
    VKB_INFO("texcensus %.0f s: device %u (%s) sampled-only %u images %.1f MB | used last %.0f s %.1f MB (%u) | last %.0f s %.1f MB (%u) = %.0f %% | "
             "idle %.0f s %.1f MB (%u), never used %.1f MB (%u) | written last %.0f s %.1f MB (%u) | targets/storage %.1f MB (%u) | "
             "uses %llu (template %llu, push %llu), binds %llu (uses through binds %llu), unknown views %llu",
             p, u->t->id, u->t->proc ? u->t->proc->comm : "?", nso, MB(so), p, MB(a), na, win, MB(b), nb, so ? 100.0 * (double)b / (double)so : 0.0, win, MB(c), nc, MB(dn), nd, win,
             MB(e), ne, MB(f), nf, (unsigned long long)u->n_uses, (unsigned long long)u->n_tmpl, (unsigned long long)u->n_push,
             (unsigned long long)u->n_binds, (unsigned long long)u->n_bind_uses, (unsigned long long)u->n_unknown);
    VKB_INFO("texcensus classes: idle %.0f s native %.1f MB (%u), BC %.1f MB (%u) | idle by size <256K %.1f MB (%u), 256K-1M %.1f MB (%u), 1-4M %.1f MB (%u), "
             "4-16M %.1f MB (%u), >=16M %.1f MB (%u) | TEXPAGE phase-1 eligible (idle, native, optimal, no alias/sparse/external, >= %llu KB) %.1f MB (%u) = %.0f %% of sampled-only",
             win, MB(idle_nat), n_idle_nat, MB(idle_bc), n_idle_bc, MB(hist[0]), nhist[0], MB(hist[1]), nhist[1], MB(hist[2]), nhist[2], MB(hist[3]), nhist[3],
             MB(hist[4]), nhist[4], (unsigned long long)(u->elig_min >> 10), MB(elig), n_elig, so ? 100.0 * (double)elig / (double)so : 0.0);
    for (int t = 0; t < 3 && top[t]; t++)
        VKB_INFO("texcensus idle: %ux%u fmt %u, %.1f MB, idle %.0f s, used %u times", top[t]->w, top[t]->h, top[t]->fmt, MB(top[t]->bytes),
                 top[t]->nused ? now - top[t]->used : now - top[t]->made, top[t]->nused);
}

void vkb_texcensus_device_init(vkb_srv_table *t)
{
    const char *v = vkb_srv_env("VKBRIDGE_TEXCENSUS");
    if (!v || !*v || !strcmp(v, "0") || t->id >= 4096) return;
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkCreateImage || !dt->vkDestroyImage || !dt->vkCreateImageView || !dt->vkDestroyImageView || !dt->vkUpdateDescriptorSets ||
        !dt->vkCmdCopyBufferToImage || !dt->vkCmdCopyImage || !dt->vkCmdBlitImage || !dt->vkCmdClearColorImage) {
        VKB_WARN("device %u: texcensus: calls missing; off", t->id);
        return;
    }
    tx_dev *u = calloc(1, sizeof(*u));
    if (!u) return;
    u->t = t;
    pthread_mutex_init(&u->lock, NULL);
    const char *ps = vkb_srv_env("VKBRIDGE_TEXCENSUS_PERIOD_S");
    u->period = ps && *ps && atof(ps) > 0 ? atof(ps) : 10.0;
    const char *em = vkb_srv_env("VKBRIDGE_TEXCENSUS_ELIG_MIN_KB");
    u->elig_min = (uint64_t)(em && *em ? atol(em) : 1024) << 10;
    u->last_line = tx_now();
    u->reqs = dt->vkGetImageMemoryRequirements;
    u->create_img = dt->vkCreateImage, dt->vkCreateImage = tx_CreateImage;
    u->destroy_img = dt->vkDestroyImage, dt->vkDestroyImage = tx_DestroyImage;
    u->create_view = dt->vkCreateImageView, dt->vkCreateImageView = tx_CreateImageView;
    u->destroy_view = dt->vkDestroyImageView, dt->vkDestroyImageView = tx_DestroyImageView;
    u->upd = dt->vkUpdateDescriptorSets, dt->vkUpdateDescriptorSets = tx_UpdateDescriptorSets;
    if (dt->vkCreateDescriptorUpdateTemplate && dt->vkDestroyDescriptorUpdateTemplate && dt->vkUpdateDescriptorSetWithTemplate) {
        u->create_tmpl = dt->vkCreateDescriptorUpdateTemplate, dt->vkCreateDescriptorUpdateTemplate = tx_CreateDescriptorUpdateTemplate;
        u->destroy_tmpl = dt->vkDestroyDescriptorUpdateTemplate, dt->vkDestroyDescriptorUpdateTemplate = tx_DestroyDescriptorUpdateTemplate;
        u->upd_tmpl = dt->vkUpdateDescriptorSetWithTemplate, dt->vkUpdateDescriptorSetWithTemplate = tx_UpdateDescriptorSetWithTemplate;
        if (dt->vkCmdPushDescriptorSetWithTemplate)
            u->push_tmpl = dt->vkCmdPushDescriptorSetWithTemplate, dt->vkCmdPushDescriptorSetWithTemplate = tx_CmdPushDescriptorSetWithTemplate;
    }
    if (dt->vkCmdBindDescriptorSets) u->bind = dt->vkCmdBindDescriptorSets, dt->vkCmdBindDescriptorSets = tx_CmdBindDescriptorSets;
    if (dt->vkCmdBindDescriptorSets2) u->bind2 = dt->vkCmdBindDescriptorSets2, dt->vkCmdBindDescriptorSets2 = tx_CmdBindDescriptorSets2;
    if (dt->vkCmdPushDescriptorSet) u->push = dt->vkCmdPushDescriptorSet, dt->vkCmdPushDescriptorSet = tx_CmdPushDescriptorSet;
    u->cp_b2i = dt->vkCmdCopyBufferToImage, dt->vkCmdCopyBufferToImage = tx_CmdCopyBufferToImage;
    u->cp_i2i = dt->vkCmdCopyImage, dt->vkCmdCopyImage = tx_CmdCopyImage;
    u->blit = dt->vkCmdBlitImage, dt->vkCmdBlitImage = tx_CmdBlitImage;
    u->clear = dt->vkCmdClearColorImage, dt->vkCmdClearColorImage = tx_CmdClearColorImage;
    if (dt->vkCmdCopyBufferToImage2) u->cp_b2i2 = dt->vkCmdCopyBufferToImage2, dt->vkCmdCopyBufferToImage2 = tx_CmdCopyBufferToImage2;
    if (dt->vkCmdCopyImage2) u->cp_i2i2 = dt->vkCmdCopyImage2, dt->vkCmdCopyImage2 = tx_CmdCopyImage2;
    if (dt->vkCmdBlitImage2) u->blit2 = dt->vkCmdBlitImage2, dt->vkCmdBlitImage2 = tx_CmdBlitImage2;
    devs[t->id] = u;
    __atomic_store_n(&last_dev, u, __ATOMIC_RELEASE);
    VKB_INFO("device %u: texcensus on (VKBRIDGE_TEXCENSUS; a line every %.0f s; %s)", t->id, u->period, t->proc ? t->proc->comm : "?");
}
