/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * fmt4444: VK_FORMAT_A4R4G4B4_UNORM_PACK16 textures sampled wrong. D3D9's A4R4G4B4 and X4R4G4B4 reach Vulkan as this format
 * through DXVK (core since Vulkan 1.3; DXVK has no other mapping for them), and the first game through the bridge that used
 * it in numbers (Trails in the Sky the 3rd: ~200 such textures, Mali-G615 r44p1) drew its world black. The startup probe
 * fmt4444 (server_probe.c) samples one texel of known bits as A4R4G4B4 and the same 16 bits as B4G4R4A4 through a swizzled
 * view; only where the first reads wrong and the second right is this fix turned on (erratum fmt4444, probe-gated, both
 * modes). Nothing is installed where the probe passes.
 *
 * The fix: B4G4R4A4_UNORM_PACK16 (core 1.0, sampled and filtered on every driver) holds the very same 16 bits in another
 * channel order. Read as B4G4R4A4, an A4R4G4B4 word gives B'=A, G'=R, R'=G, A'=B, so
 *   - an A4R4G4B4 image without attachment or storage usage, single-sample, not sparse, aliased or external, is made
 *     B4G4R4A4 for the driver (its format list too); uploads, copies and read-backs move the same bits as before;
 *   - each A4R4G4B4 view of such an image is made B4G4R4A4 with the swizzle {r=G, g=R, b=A, a=B} composed with the app's
 *     own (IDENTITY resolved first; ZERO / ONE kept): the shader sees the channels the app asked for;
 *   - vkCmdClearColorImage on it gets its colour permuted the same way (r<->g, b<->a), so the bits written are the
 *     A4R4G4B4 encoding of the app's colour;
 *   - a blit between such an image and an image of another format would convert by channel names and exchange them: said
 *     once (no such blit seen in D3D9 textures, whose mips DXVK makes by rendering - attachment usage, not made B4G4R4A4);
 *     between two such images (same order on both sides) it is right.
 * Views of other formats (a mutable image's R16 view) see the same bits as before. Memory: none (same size per texel).
 *
 * Imitation (host, VKBRIDGE_ERRATA_IMITATE=fmt4444): A4R4G4B4 views read black - their red, green and blue swizzled to
 * ZERO, alpha kept - beneath the fix; B4G4R4A4 views, which the fix makes, are untouched.
 *
 * The record of made-over images is one per server process (handles are unique in it), so a view made on another device's
 * thread still finds its image.
 */
#define _GNU_SOURCE
#include "server_errata.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define NB 64
#define A4 VK_FORMAT_A4R4G4B4_UNORM_PACK16
#define B4 VK_FORMAT_B4G4R4A4_UNORM_PACK16

/* ------------------------------------------------------------------ the imitation (host) */

static VKAPI_ATTR VkResult VKAPI_CALL imi_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                          VkImageView *out)
{
    vkb_errata_dev *e = vkb_errata_cur();
    PFN_vkCreateImageView next = e && e->fmt4444_imi_next ? e->fmt4444_imi_next : vkb_errata_next(1)->vkCreateImageView;
    if (!ci || ci->format != A4) return next(d, ci, a, out);
    VkImageViewCreateInfo c = *ci;
    c.components.r = c.components.g = c.components.b = VK_COMPONENT_SWIZZLE_ZERO;
    return next(d, &c, a, out);
}

void vkb_errata_fmt4444_imitate(vkb_srv_table *t, vkb_errata_dev *e)
{
    e->fmt4444_imi_next = t->real.vkCreateImageView;
    ERRATA_HOOK(t, vkCreateImageView, imi_CreateImageView);
}

/* ------------------------------------------------------------------ the fix */

typedef struct f4_img {
    VkImage image;
    uint32_t table; /* the device that made it: its records go with it */
    struct f4_img *next;
} f4_img;

/* made-over images, every device of this process */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static f4_img *g_imgs[NB];
static unsigned g_live; /* records alive (under g_lock): the command wrappers look only when some are */

struct vkb_errata_fmt4444 {
    uint32_t table;
    unsigned made, views, clears; /* this device's counts (atomic) */
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkCreateImageView create_view;
    PFN_vkCmdClearColorImage clear;
    PFN_vkCmdBlitImage blit;
    PFN_vkCmdBlitImage2 blit2;
};

/* what a wrapper calls next where the call's device has no fix (a server thread's call falls back to the last device made):
 * the first install's functions, the same driver functions for every device of this GPU. Never freed. */
static struct vkb_errata_fmt4444 g_next;
static int g_next_set;

#define NX(f) ((f) ? (f) : &g_next)

static unsigned hb(uint64_t h)
{
    return (unsigned)((h >> 4) ^ (h >> 13)) % NB;
}

static struct vkb_errata_fmt4444 *fix_of(void)
{
    vkb_errata_dev *e = vkb_errata_cur();
    return e ? e->fmt4444 : NULL;
}

static int made_over(VkImage image)
{
    if (!image || !__atomic_load_n(&g_live, __ATOMIC_ACQUIRE)) return 0;
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (f4_img *i = g_imgs[hb((uint64_t)(uintptr_t)image)]; i && !found; i = i->next) found = i->image == image;
    pthread_mutex_unlock(&g_lock);
    return found;
}

/* An A4R4G4B4 image the fix holds as B4G4R4A4 */
static int fix_wants(const VkImageCreateInfo *ci)
{
    const VkImageUsageFlags bad = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                  VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    if (!ci || ci->format != A4 || (ci->usage & bad) || ci->samples != VK_SAMPLE_COUNT_1_BIT) return 0;
    if (ci->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) return 0;
    if (ci->flags & (VK_IMAGE_CREATE_ALIAS_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT |
                     VK_IMAGE_CREATE_SPARSE_ALIASED_BIT | VK_IMAGE_CREATE_DISJOINT_BIT))
        return 0;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO || b->sType == VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID ||
            b->sType == VK_STRUCTURE_TYPE_IMAGE_SWAPCHAIN_CREATE_INFO_KHR)
            return 0; /* its bytes are shared with someone who reads them as the client's format */
    return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL fix_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    struct vkb_errata_fmt4444 *f = fix_of();
    if (!f || !fix_wants(ci)) return NX(f)->create_image(d, ci, a, out);
    VkImageCreateInfo c = *ci;
    c.format = B4;
    VkImageFormatListCreateInfo *fl = NULL;
    for (VkBaseOutStructure *b = (VkBaseOutStructure *)ci->pNext; b && !fl; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) fl = (VkImageFormatListCreateInfo *)b;
    VkFormat list[16];
    const VkFormat *keep = NULL;
    if (fl && fl->viewFormatCount && fl->pViewFormats) {
        if (fl->viewFormatCount > 16) return f->create_image(d, ci, a, out); /* not made over: a list this long is no D3D9 texture */
        keep = fl->pViewFormats;
        for (uint32_t k = 0; k < fl->viewFormatCount; k++) list[k] = keep[k] == A4 ? B4 : keep[k];
        fl->pViewFormats = list;
    }
    VkResult r = f->create_image(d, &c, a, out);
    if (keep) fl->pViewFormats = keep;
    if (r != VK_SUCCESS) {
        /* the driver refused the B4G4R4A4 form: the image as the app asked (as without the fix) */
        VKB_ONCE(VKB_LOG_WARN, "fmt4444: the driver refused an A4R4G4B4 image as B4G4R4A4 (%d): made as asked", r);
        return f->create_image(d, ci, a, out);
    }
    f4_img *i = calloc(1, sizeof(*i));
    if (!i) return r; /* unrecorded: its views stay unswizzled (as without the fix) */
    i->image = *out;
    i->table = f->table;
    pthread_mutex_lock(&g_lock);
    unsigned h = hb((uint64_t)(uintptr_t)*out);
    i->next = g_imgs[h];
    g_imgs[h] = i;
    g_live++;
    pthread_mutex_unlock(&g_lock);
    unsigned n = __atomic_add_fetch(&f->made, 1, __ATOMIC_RELAXED);
    if (n <= 3) {
        vkb_srv_table *t = vkb_srv_current_table();
        VKB_INFO("fmt4444: image %llx (pid %d) %ux%u A4R4G4B4 held as B4G4R4A4 (usage 0x%x, mips %u, flags 0x%x)",
                 (unsigned long long)(uintptr_t)*out, t && t->proc ? t->proc->pid : 0, ci->extent.width, ci->extent.height, ci->usage,
                 ci->mipLevels, ci->flags);
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL fix_DestroyImage(VkDevice d, VkImage image, const VkAllocationCallbacks *a)
{
    struct vkb_errata_fmt4444 *f = fix_of();
    if (image && __atomic_load_n(&g_live, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g_lock);
        for (f4_img **pp = &g_imgs[hb((uint64_t)(uintptr_t)image)]; *pp; pp = &(*pp)->next)
            if ((*pp)->image == image) {
                f4_img *i = *pp;
                *pp = i->next;
                free(i);
                g_live--;
                break;
            }
        pthread_mutex_unlock(&g_lock);
    }
    NX(f)->destroy_image(d, image, a);
}

/* The physical channel (of the B4G4R4A4 view) that holds logical channel s (R, G, B, A of the app's A4R4G4B4) */
static VkComponentSwizzle phys(VkComponentSwizzle s, VkComponentSwizzle own)
{
    if (s == VK_COMPONENT_SWIZZLE_IDENTITY) s = own;
    switch (s) {
    case VK_COMPONENT_SWIZZLE_R: return VK_COMPONENT_SWIZZLE_G;
    case VK_COMPONENT_SWIZZLE_G: return VK_COMPONENT_SWIZZLE_R;
    case VK_COMPONENT_SWIZZLE_B: return VK_COMPONENT_SWIZZLE_A;
    case VK_COMPONENT_SWIZZLE_A: return VK_COMPONENT_SWIZZLE_B;
    default: return s; /* ZERO, ONE */
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL fix_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                          VkImageView *out)
{
    struct vkb_errata_fmt4444 *f = fix_of();
    if (!ci || ci->format != A4 || !made_over(ci->image)) return NX(f)->create_view(d, ci, a, out);
    VkImageViewCreateInfo c = *ci;
    c.format = B4;
    c.components.r = phys(ci->components.r, VK_COMPONENT_SWIZZLE_R);
    c.components.g = phys(ci->components.g, VK_COMPONENT_SWIZZLE_G);
    c.components.b = phys(ci->components.b, VK_COMPONENT_SWIZZLE_B);
    c.components.a = phys(ci->components.a, VK_COMPONENT_SWIZZLE_A);
    if (f) __atomic_add_fetch(&f->views, 1, __ATOMIC_RELAXED);
    return NX(f)->create_view(d, &c, a, out);
}

static VKAPI_ATTR void VKAPI_CALL fix_CmdClearColorImage(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const VkClearColorValue *col,
                                                         uint32_t n, const VkImageSubresourceRange *ranges)
{
    struct vkb_errata_fmt4444 *f = fix_of();
    if (!col || !made_over(image)) {
        NX(f)->clear(cb, image, layout, col, n, ranges);
        return;
    }
    /* B4G4R4A4's R, G, B, A hold the app's G, R, A, B */
    VkClearColorValue p;
    p.float32[0] = col->float32[1];
    p.float32[1] = col->float32[0];
    p.float32[2] = col->float32[3];
    p.float32[3] = col->float32[2];
    if (f) __atomic_add_fetch(&f->clears, 1, __ATOMIC_RELAXED);
    NX(f)->clear(cb, image, layout, &p, n, ranges);
}

static void blit_note(VkImage src, VkImage dst)
{
    if (made_over(src) != made_over(dst))
        VKB_ONCE(VKB_LOG_WARN, "fmt4444: a blit between an A4R4G4B4 texture held as B4G4R4A4 and an image of another format: its red/green and "
                               "blue/alpha come out exchanged");
}

static VKAPI_ATTR void VKAPI_CALL fix_CmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t n,
                                                   const VkImageBlit *r, VkFilter filter)
{
    struct vkb_errata_fmt4444 *f = fix_of();
    blit_note(src, dst);
    NX(f)->blit(cb, src, sl, dst, dl, n, r, filter);
}

static VKAPI_ATTR void VKAPI_CALL fix_CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2 *bi)
{
    struct vkb_errata_fmt4444 *f = fix_of();
    if (bi) blit_note(bi->srcImage, bi->dstImage);
    NX(f)->blit2(cb, bi);
}

void vkb_errata_fmt4444_install(vkb_srv_table *t, vkb_errata_dev *e)
{
    if (e->fmt4444) return;
    struct vkb_errata_fmt4444 *f = calloc(1, sizeof(*f));
    if (!f) return;
    f->table = t->id;
    f->create_image = t->real.vkCreateImage;
    f->destroy_image = t->real.vkDestroyImage;
    f->create_view = t->real.vkCreateImageView;
    f->clear = t->real.vkCmdClearColorImage;
    f->blit = t->real.vkCmdBlitImage;
    f->blit2 = t->real.vkCmdBlitImage2;
    if (!f->create_image || !f->destroy_image || !f->create_view || !f->clear) {
        free(f);
        return;
    }
    e->fmt4444 = f;
    if (!__atomic_exchange_n(&g_next_set, 1, __ATOMIC_ACQ_REL)) {
        g_next.create_image = f->create_image, g_next.destroy_image = f->destroy_image, g_next.create_view = f->create_view;
        g_next.clear = f->clear, g_next.blit = f->blit, g_next.blit2 = f->blit2;
    }
    ERRATA_HOOK(t, vkCreateImage, fix_CreateImage);
    ERRATA_HOOK(t, vkDestroyImage, fix_DestroyImage);
    ERRATA_HOOK(t, vkCreateImageView, fix_CreateImageView);
    ERRATA_HOOK(t, vkCmdClearColorImage, fix_CmdClearColorImage);
    if (f->blit) ERRATA_HOOK(t, vkCmdBlitImage, fix_CmdBlitImage);
    if (f->blit2) ERRATA_HOOK(t, vkCmdBlitImage2, fix_CmdBlitImage2);
    vkb_errata_info_once("errata: fmt4444: A4R4G4B4 textures held as B4G4R4A4 (the same bits), their views swizzled back");
}

void vkb_errata_fmt4444_destroy(vkb_srv_table *t, vkb_errata_dev *e)
{
    (void)t;
    struct vkb_errata_fmt4444 *f = e->fmt4444;
    if (!f) return;
    /* images the app left alive: their handles may come back on another device */
    pthread_mutex_lock(&g_lock);
    for (int b = 0; b < NB; b++)
        for (f4_img **pp = &g_imgs[b]; *pp;)
            if ((*pp)->table == f->table) {
                f4_img *i = *pp;
                *pp = i->next;
                free(i);
                g_live--;
            } else
                pp = &(*pp)->next;
    pthread_mutex_unlock(&g_lock);
    if (f->made && !e->probe)
        VKB_INFO("fmt4444: device %u: %u A4R4G4B4 image(s) held as B4G4R4A4, %u view(s) swizzled back, %u clear(s) permuted", f->table, f->made,
                 f->views, f->clears);
    free(f);
    e->fmt4444 = NULL;
}
