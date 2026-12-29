/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * msaa2_as_4 (idea from PR #35 by yujikaido): Mali drivers offer 1x and 4x MSAA and no 2x
 * (framebufferColorSampleCounts 0x5 on the Mali-G77's r32p1). DXVK 1.10's D3D9 offers games 2x
 * anyway, so a game that picks it (Tales of Symphonia) fails making its 2x render targets and
 * quits. Where the driver has 4x and not 2x (the decision's "not needed" check, server_errata.c),
 * the clients are offered 2x and every 2x object is made with 4 samples at the driver:
 *
 *   offered    the limits' sample counts (framebuffer colour/depth/stencil/no-attachments, sampled
 *              colour/integer/depth/stencil, storage; Vulkan 1.2's framebufferIntegerColor) and
 *              each image format's sampleCounts gain 2x wherever they have 4x; a sparse format
 *              query for 2x is answered as for 4x;
 *   made       VkImageCreateInfo (also through vkGetDeviceImageMemoryRequirements and friends),
 *              render pass attachments (1 and 2), VkMultisampledRenderToSingleSampledInfoEXT,
 *              pipelines' rasterizationSamples, vkCmdSetRasterizationSamplesEXT and secondary
 *              command buffers' inheritance rendering info: 2 becomes 4;
 *   masks      a 2x sample mask (the pipeline's pSampleMask, vkCmdSetSampleMaskEXT) is widened
 *              to 4 samples with samples 2 and 3 following 0 and 1, so a mask that keeps one of
 *              two samples keeps two of four: the same coverage after the resolve.
 * Resolves (render pass, dynamic rendering, vkCmdResolveImage) average all 4; copies between 2x
 * images are copies between 4x ones. What shaders see differs: gl_SampleID runs to 3 and a
 * multisampled image reports 4 samples (a shader that loops over samples 0-1 reads half of them),
 * and a shader's own gl_SampleMask output is not widened (D3D9 has none).
 *
 * The layer sits just above the driver, so the bridge's own layers see the client's 2x.
 *
 * Imitation (host, VKBRIDGE_ERRATA_IMITATE=msaa2_as_4): the driver offers 1x and 4x only (the
 * limits and format queries lose 2x, 8x and 16x, and the decision sees that), and a 2x image,
 * render pass or pipeline that reaches it fails (counted).
 */
#define _GNU_SOURCE
#include "server_errata.h"

#include <stdlib.h>
#include <string.h>

#define S2 VK_SAMPLE_COUNT_2_BIT
#define S4 VK_SAMPLE_COUNT_4_BIT

typedef struct vkb_errata_msaa {
    vkb_dispatch fix, imi;
    uint64_t images, passes, pipelines, dyn_samples, masks, infos;
    uint64_t imi_refused, imi_dynamic;
} vkb_errata_msaa;

static vkb_errata_msaa *last_msaa;

#define ADD(x, n) __atomic_add_fetch(&(x), (n), __ATOMIC_RELAXED)

static vkb_errata_msaa *M(void)
{
    vkb_errata_dev *e = vkb_errata_cur();
    return e && e->msaa ? e->msaa : __atomic_load_n(&last_msaa, __ATOMIC_ACQUIRE);
}

static VkSampleCountFlags widen(VkSampleCountFlags c)
{
    return (c & S4) ? c | S2 : c;
}

/* A 2x sample mask word as a 4x one: samples 2 and 3 follow 0 and 1 */
static VkSampleMask widen_mask(VkSampleMask m)
{
    return (m & 3u) | ((m & 3u) << 2);
}

/* ------------------------------------------------------------------ what the clients are offered */

static const vkb_srv_table *query_inst(void)
{
    const vkb_srv_table *t = vkb_srv_current_table();
    return t && t->is_device ? t->parent : t;
}

/* imitation: the driver's counts as a 1x/4x-only driver's; fix: 2x wherever 4x */
static VkSampleCountFlags counts(VkSampleCountFlags c, int imi, int on)
{
    if (imi) c &= VKB_MSAA_IMITATED_COUNTS;
    return on ? widen(c) : c;
}

static int offered(const vkb_srv_table *t, VkPhysicalDevice pd)
{
    char why[320];
    if (!vkb_errata_msaa2_on(t, pd, why, sizeof(why))) return 0;
    vkb_errata_info_once("errata: msaa2_as_4: 2x MSAA offered to clients and made as 4x (%s) - PR #35", why);
    return 1;
}

static void limits(VkPhysicalDeviceLimits *l, int imi, int on)
{
    l->framebufferColorSampleCounts = counts(l->framebufferColorSampleCounts, imi, on);
    l->framebufferDepthSampleCounts = counts(l->framebufferDepthSampleCounts, imi, on);
    l->framebufferStencilSampleCounts = counts(l->framebufferStencilSampleCounts, imi, on);
    l->framebufferNoAttachmentsSampleCounts = counts(l->framebufferNoAttachmentsSampleCounts, imi, on);
    l->sampledImageColorSampleCounts = counts(l->sampledImageColorSampleCounts, imi, on);
    l->sampledImageIntegerSampleCounts = counts(l->sampledImageIntegerSampleCounts, imi, on);
    l->sampledImageDepthSampleCounts = counts(l->sampledImageDepthSampleCounts, imi, on);
    l->sampledImageStencilSampleCounts = counts(l->sampledImageStencilSampleCounts, imi, on);
    l->storageImageSampleCounts = counts(l->storageImageSampleCounts, imi, on);
}

static VKAPI_ATTR void VKAPI_CALL q_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p)
{
    const vkb_srv_table *t = query_inst();
    if (!t || !t->msaa_p1) return;
    t->msaa_p1(pd, p);
    int imi = vkb_errata_imitated(VKB_ERRATUM_MSAA2_AS_4), on = offered(t, pd);
    if (imi || on) limits(&p->limits, imi, on);
}

static VKAPI_ATTR void VKAPI_CALL q_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p)
{
    const vkb_srv_table *t = query_inst();
    if (!t || !t->msaa_p2) return;
    t->msaa_p2(pd, p);
    int imi = vkb_errata_imitated(VKB_ERRATUM_MSAA2_AS_4), on = offered(t, pd);
    if (!imi && !on) return;
    limits(&p->properties.limits, imi, on);
    for (VkBaseOutStructure *b = p->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES) {
            VkPhysicalDeviceVulkan12Properties *v = (void *)b;
            v->framebufferIntegerColorSampleCounts = counts(v->framebufferIntegerColorSampleCounts, imi, on);
        }
}

static VKAPI_ATTR VkResult VKAPI_CALL q_GetPhysicalDeviceImageFormatProperties(VkPhysicalDevice pd, VkFormat f, VkImageType type,
                                                                               VkImageTiling tiling, VkImageUsageFlags usage,
                                                                               VkImageCreateFlags flags, VkImageFormatProperties *p)
{
    const vkb_srv_table *t = query_inst();
    if (!t || !t->msaa_if1) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = t->msaa_if1(pd, f, type, tiling, usage, flags, p);
    if (r == VK_SUCCESS) p->sampleCounts = counts(p->sampleCounts, vkb_errata_imitated(VKB_ERRATUM_MSAA2_AS_4), offered(t, pd));
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL q_GetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2 *i,
                                                                                VkImageFormatProperties2 *p)
{
    const vkb_srv_table *t = query_inst();
    if (!t || !t->msaa_if2) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = t->msaa_if2(pd, i, p);
    if (r == VK_SUCCESS)
        p->imageFormatProperties.sampleCounts =
            counts(p->imageFormatProperties.sampleCounts, vkb_errata_imitated(VKB_ERRATUM_MSAA2_AS_4), offered(t, pd));
    return r;
}

/* Sparse: 2x answered as 4x; the imitation has nothing for counts it does not offer */
static VkSampleCountFlagBits sparse_samples(const vkb_srv_table *t, VkPhysicalDevice pd, VkSampleCountFlagBits s, int *none)
{
    *none = vkb_errata_imitated(VKB_ERRATUM_MSAA2_AS_4) && s != S2 && !(s & VKB_MSAA_IMITATED_COUNTS);
    if (s == S2) {
        if (offered(t, pd)) return S4;
        *none = vkb_errata_imitated(VKB_ERRATUM_MSAA2_AS_4);
    }
    return s;
}

static VKAPI_ATTR void VKAPI_CALL q_GetPhysicalDeviceSparseImageFormatProperties(VkPhysicalDevice pd, VkFormat f, VkImageType type,
                                                                                 VkSampleCountFlagBits s, VkImageUsageFlags usage,
                                                                                 VkImageTiling tiling, uint32_t *n,
                                                                                 VkSparseImageFormatProperties *p)
{
    const vkb_srv_table *t = query_inst();
    if (!t || !t->msaa_sp1) {
        *n = 0;
        return;
    }
    int none;
    s = sparse_samples(t, pd, s, &none);
    if (none) {
        *n = 0;
        return;
    }
    t->msaa_sp1(pd, f, type, s, usage, tiling, n, p);
}

static VKAPI_ATTR void VKAPI_CALL q_GetPhysicalDeviceSparseImageFormatProperties2(VkPhysicalDevice pd,
                                                                                  const VkPhysicalDeviceSparseImageFormatInfo2 *i, uint32_t *n,
                                                                                  VkSparseImageFormatProperties2 *p)
{
    const vkb_srv_table *t = query_inst();
    if (!t || !t->msaa_sp2) {
        *n = 0;
        return;
    }
    int none;
    VkPhysicalDeviceSparseImageFormatInfo2 info = *i;
    info.samples = sparse_samples(t, pd, i->samples, &none);
    if (none) {
        *n = 0;
        return;
    }
    t->msaa_sp2(pd, &info, n, p);
}

void vkb_errata_msaa_instance_install(vkb_srv_table *t)
{
    /* the decision is asked per query (per physical device), as fp16_hide's; over every other
     * wrapper of these queries, so what the clients are shown is the last word */
    if (t->dt.vkGetPhysicalDeviceProperties)
        t->msaa_p1 = t->dt.vkGetPhysicalDeviceProperties, t->dt.vkGetPhysicalDeviceProperties = q_GetPhysicalDeviceProperties;
    if (t->dt.vkGetPhysicalDeviceProperties2)
        t->msaa_p2 = t->dt.vkGetPhysicalDeviceProperties2, t->dt.vkGetPhysicalDeviceProperties2 = q_GetPhysicalDeviceProperties2;
    if (t->dt.vkGetPhysicalDeviceImageFormatProperties)
        t->msaa_if1 = t->dt.vkGetPhysicalDeviceImageFormatProperties,
        t->dt.vkGetPhysicalDeviceImageFormatProperties = q_GetPhysicalDeviceImageFormatProperties;
    if (t->dt.vkGetPhysicalDeviceImageFormatProperties2)
        t->msaa_if2 = t->dt.vkGetPhysicalDeviceImageFormatProperties2,
        t->dt.vkGetPhysicalDeviceImageFormatProperties2 = q_GetPhysicalDeviceImageFormatProperties2;
    if (t->dt.vkGetPhysicalDeviceSparseImageFormatProperties)
        t->msaa_sp1 = t->dt.vkGetPhysicalDeviceSparseImageFormatProperties,
        t->dt.vkGetPhysicalDeviceSparseImageFormatProperties = q_GetPhysicalDeviceSparseImageFormatProperties;
    if (t->dt.vkGetPhysicalDeviceSparseImageFormatProperties2)
        t->msaa_sp2 = t->dt.vkGetPhysicalDeviceSparseImageFormatProperties2,
        t->dt.vkGetPhysicalDeviceSparseImageFormatProperties2 = q_GetPhysicalDeviceSparseImageFormatProperties2;
}

/* ------------------------------------------------------------------ the fix: 2 samples made as 4 */

/* VkMultisampledRenderToSingleSampledInfoEXT and VkCommandBufferInheritanceRenderingInfo deep in a
 * chain: set to 4 for the driver's call and put back after (the chain belongs to the caller) */
#define PATCH_MAX 32
typedef struct {
    VkSampleCountFlagBits *at[PATCH_MAX];
    int n;
} patches;

static void patch_chain(patches *p, const void *chain)
{
    for (const VkBaseInStructure *b = chain; b; b = b->pNext) {
        VkSampleCountFlagBits *s = NULL;
        if (b->sType == VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT)
            s = &((VkMultisampledRenderToSingleSampledInfoEXT *)b)->rasterizationSamples;
        else if (b->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO)
            s = &((VkCommandBufferInheritanceRenderingInfo *)b)->rasterizationSamples;
        if (s && *s == S2 && p->n < PATCH_MAX) {
            *s = S4;
            p->at[p->n++] = s;
        }
    }
}

static void unpatch(patches *p)
{
    for (int i = 0; i < p->n; i++) *p->at[i] = S2;
}

static VKAPI_ATTR VkResult VKAPI_CALL f_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    vkb_errata_msaa *m = M();
    if (ci->samples != S2) return m->fix.vkCreateImage(d, ci, a, out);
    VkImageCreateInfo c = *ci;
    c.samples = S4;
    if (!__atomic_fetch_add(&m->images, 1, __ATOMIC_RELAXED))
        vkb_errata_info_once("errata: msaa2_as_4: a 2x image (format %d, %ux%u) made with 4 samples", ci->format, ci->extent.width,
                             ci->extent.height);
    return m->fix.vkCreateImage(d, &c, a, out);
}

static VKAPI_ATTR void VKAPI_CALL f_GetDeviceImageMemoryRequirements(VkDevice d, const VkDeviceImageMemoryRequirements *i,
                                                                     VkMemoryRequirements2 *req)
{
    vkb_errata_msaa *m = M();
    if (!i->pCreateInfo || i->pCreateInfo->samples != S2) {
        m->fix.vkGetDeviceImageMemoryRequirements(d, i, req);
        return;
    }
    VkImageCreateInfo c = *i->pCreateInfo;
    c.samples = S4;
    VkDeviceImageMemoryRequirements info = *i;
    info.pCreateInfo = &c;
    ADD(m->infos, 1);
    m->fix.vkGetDeviceImageMemoryRequirements(d, &info, req);
}

static VKAPI_ATTR void VKAPI_CALL f_GetDeviceImageSparseMemoryRequirements(VkDevice d, const VkDeviceImageMemoryRequirements *i, uint32_t *n,
                                                                           VkSparseImageMemoryRequirements2 *req)
{
    vkb_errata_msaa *m = M();
    if (!i->pCreateInfo || i->pCreateInfo->samples != S2) {
        m->fix.vkGetDeviceImageSparseMemoryRequirements(d, i, n, req);
        return;
    }
    VkImageCreateInfo c = *i->pCreateInfo;
    c.samples = S4;
    VkDeviceImageMemoryRequirements info = *i;
    info.pCreateInfo = &c;
    ADD(m->infos, 1);
    m->fix.vkGetDeviceImageSparseMemoryRequirements(d, &info, n, req);
}

static VKAPI_ATTR void VKAPI_CALL f_GetDeviceImageSubresourceLayout(VkDevice d, const VkDeviceImageSubresourceInfo *i, VkSubresourceLayout2 *l)
{
    vkb_errata_msaa *m = M();
    if (!i->pCreateInfo || i->pCreateInfo->samples != S2) {
        m->fix.vkGetDeviceImageSubresourceLayout(d, i, l);
        return;
    }
    VkImageCreateInfo c = *i->pCreateInfo;
    c.samples = S4;
    VkDeviceImageSubresourceInfo info = *i;
    info.pCreateInfo = &c;
    ADD(m->infos, 1);
    m->fix.vkGetDeviceImageSubresourceLayout(d, &info, l);
}

static VKAPI_ATTR VkResult VKAPI_CALL f_CreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a,
                                                         VkRenderPass *out)
{
    vkb_errata_msaa *m = M();
    uint32_t n2 = 0;
    for (uint32_t i = 0; i < ci->attachmentCount; i++) n2 += ci->pAttachments[i].samples == S2;
    if (!n2) return m->fix.vkCreateRenderPass(d, ci, a, out);
    VkAttachmentDescription *at = malloc(ci->attachmentCount * sizeof(*at));
    if (!at) return VK_ERROR_OUT_OF_HOST_MEMORY;
    memcpy(at, ci->pAttachments, ci->attachmentCount * sizeof(*at));
    for (uint32_t i = 0; i < ci->attachmentCount; i++)
        if (at[i].samples == S2) at[i].samples = S4;
    VkRenderPassCreateInfo c = *ci;
    c.pAttachments = at;
    ADD(m->passes, 1);
    VkResult r = m->fix.vkCreateRenderPass(d, &c, a, out);
    free(at);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL f_CreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *a,
                                                          VkRenderPass *out)
{
    vkb_errata_msaa *m = M();
    uint32_t n2 = 0;
    for (uint32_t i = 0; i < ci->attachmentCount; i++) n2 += ci->pAttachments[i].samples == S2;
    patches p = {0};
    for (uint32_t i = 0; i < ci->subpassCount; i++) patch_chain(&p, ci->pSubpasses[i].pNext);
    if (!n2 && !p.n) return m->fix.vkCreateRenderPass2(d, ci, a, out);
    VkAttachmentDescription2 *at = NULL;
    VkRenderPassCreateInfo2 c = *ci;
    if (n2) {
        at = malloc(ci->attachmentCount * sizeof(*at));
        if (!at) {
            unpatch(&p);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        memcpy(at, ci->pAttachments, ci->attachmentCount * sizeof(*at));
        for (uint32_t i = 0; i < ci->attachmentCount; i++)
            if (at[i].samples == S2) at[i].samples = S4;
        c.pAttachments = at;
    }
    ADD(m->passes, 1);
    VkResult r = m->fix.vkCreateRenderPass2(d, &c, a, out);
    unpatch(&p);
    free(at);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL f_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                                                const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                                VkPipeline *out)
{
    vkb_errata_msaa *m = M();
    uint32_t n2 = 0;
    for (uint32_t i = 0; i < n; i++) n2 += ci[i].pMultisampleState && ci[i].pMultisampleState->rasterizationSamples == S2;
    if (!n2) return m->fix.vkCreateGraphicsPipelines(d, cache, n, ci, a, out);
    VkGraphicsPipelineCreateInfo *c = malloc(n * sizeof(*c));
    VkPipelineMultisampleStateCreateInfo *ms = malloc(n * sizeof(*ms));
    VkSampleMask *mask = malloc(n * sizeof(*mask));
    if (!c || !ms || !mask) {
        free(c), free(ms), free(mask);
        for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    memcpy(c, ci, n * sizeof(*c));
    for (uint32_t i = 0; i < n; i++) {
        if (!ci[i].pMultisampleState || ci[i].pMultisampleState->rasterizationSamples != S2) continue;
        ms[i] = *ci[i].pMultisampleState;
        ms[i].rasterizationSamples = S4;
        if (ms[i].pSampleMask) {
            mask[i] = widen_mask(ms[i].pSampleMask[0]);
            ms[i].pSampleMask = &mask[i];
            ADD(m->masks, 1);
        }
        c[i].pMultisampleState = &ms[i];
    }
    ADD(m->pipelines, n2);
    VkResult r = m->fix.vkCreateGraphicsPipelines(d, cache, n, c, a, out);
    free(c), free(ms), free(mask);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL f_CmdSetRasterizationSamplesEXT(VkCommandBuffer cb, VkSampleCountFlagBits s)
{
    vkb_errata_msaa *m = M();
    if (s == S2) ADD(m->dyn_samples, 1), s = S4;
    m->fix.vkCmdSetRasterizationSamplesEXT(cb, s);
}

static VKAPI_ATTR void VKAPI_CALL f_CmdSetSampleMaskEXT(VkCommandBuffer cb, VkSampleCountFlagBits s, const VkSampleMask *mask)
{
    vkb_errata_msaa *m = M();
    if (s != S2) {
        m->fix.vkCmdSetSampleMaskEXT(cb, s, mask);
        return;
    }
    VkSampleMask w = widen_mask(mask ? mask[0] : ~0u);
    ADD(m->masks, 1);
    m->fix.vkCmdSetSampleMaskEXT(cb, S4, &w);
}

static VKAPI_ATTR void VKAPI_CALL f_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    vkb_errata_msaa *m = M();
    patches p = {0};
    patch_chain(&p, ri->pNext);
    m->fix.vkCmdBeginRendering(cb, ri);
    unpatch(&p);
}

static VKAPI_ATTR VkResult VKAPI_CALL f_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi)
{
    vkb_errata_msaa *m = M();
    patches p = {0};
    if (bi->pInheritanceInfo) patch_chain(&p, bi->pInheritanceInfo->pNext);
    VkResult r = m->fix.vkBeginCommandBuffer(cb, bi);
    unpatch(&p);
    return r;
}

/* ------------------------------------------------------------------ the imitation: 1x and 4x only */

static int unoffered(VkSampleCountFlagBits s)
{
    return !(s & VKB_MSAA_IMITATED_COUNTS);
}

static void refused(vkb_errata_msaa *m, const char *what, VkSampleCountFlagBits s)
{
    if (!__atomic_fetch_add(&m->imi_refused, 1, __ATOMIC_RELAXED))
        VKB_WARN("errata: msaa2_as_4 imitation: %s with %d samples refused (the driver offers 1x and 4x)", what, (int)s);
}

static VKAPI_ATTR VkResult VKAPI_CALL i_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    vkb_errata_msaa *m = M();
    if (unoffered(ci->samples)) {
        refused(m, "an image", ci->samples);
        *out = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return m->imi.vkCreateImage(d, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL i_CreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a,
                                                         VkRenderPass *out)
{
    vkb_errata_msaa *m = M();
    for (uint32_t i = 0; i < ci->attachmentCount; i++)
        if (unoffered(ci->pAttachments[i].samples)) {
            refused(m, "a render pass attachment", ci->pAttachments[i].samples);
            *out = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    return m->imi.vkCreateRenderPass(d, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL i_CreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *a,
                                                          VkRenderPass *out)
{
    vkb_errata_msaa *m = M();
    for (uint32_t i = 0; i < ci->attachmentCount; i++)
        if (unoffered(ci->pAttachments[i].samples)) {
            refused(m, "a render pass attachment", ci->pAttachments[i].samples);
            *out = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    return m->imi.vkCreateRenderPass2(d, ci, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL i_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
                                                                const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                                VkPipeline *out)
{
    vkb_errata_msaa *m = M();
    for (uint32_t i = 0; i < n; i++)
        if (ci[i].pMultisampleState && unoffered(ci[i].pMultisampleState->rasterizationSamples)) {
            refused(m, "a pipeline", ci[i].pMultisampleState->rasterizationSamples);
            for (uint32_t j = 0; j < n; j++) out[j] = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    return m->imi.vkCreateGraphicsPipelines(d, cache, n, ci, a, out);
}

static VKAPI_ATTR void VKAPI_CALL i_CmdSetRasterizationSamplesEXT(VkCommandBuffer cb, VkSampleCountFlagBits s)
{
    vkb_errata_msaa *m = M();
    if (unoffered(s)) ADD(m->imi_dynamic, 1);
    m->imi.vkCmdSetRasterizationSamplesEXT(cb, s);
}

/* ------------------------------------------------------------------ installs */

static vkb_errata_msaa *msaa_get(vkb_errata_dev *e)
{
    if (e->msaa) return e->msaa;
    vkb_errata_msaa *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    e->msaa = m;
    if (!e->probe) __atomic_store_n(&last_msaa, m, __ATOMIC_RELEASE);
    return m;
}

void vkb_errata_msaa_install(vkb_srv_table *t, vkb_errata_dev *e)
{
    vkb_errata_msaa *m = msaa_get(e);
    if (!m) return;
    m->fix = t->real;
    ERRATA_HOOK(t, vkCreateImage, f_CreateImage);
    ERRATA_HOOK(t, vkGetDeviceImageMemoryRequirements, f_GetDeviceImageMemoryRequirements);
    ERRATA_HOOK(t, vkGetDeviceImageSparseMemoryRequirements, f_GetDeviceImageSparseMemoryRequirements);
    ERRATA_HOOK(t, vkGetDeviceImageSubresourceLayout, f_GetDeviceImageSubresourceLayout);
    ERRATA_HOOK(t, vkCreateRenderPass, f_CreateRenderPass);
    ERRATA_HOOK(t, vkCreateRenderPass2, f_CreateRenderPass2);
    ERRATA_HOOK(t, vkCreateGraphicsPipelines, f_CreateGraphicsPipelines);
    ERRATA_HOOK(t, vkCmdSetRasterizationSamplesEXT, f_CmdSetRasterizationSamplesEXT);
    ERRATA_HOOK(t, vkCmdSetSampleMaskEXT, f_CmdSetSampleMaskEXT);
    ERRATA_HOOK(t, vkCmdBeginRendering, f_CmdBeginRendering);
    ERRATA_HOOK(t, vkBeginCommandBuffer, f_BeginCommandBuffer);
    vkb_errata_info_once("errata: msaa2_as_4: 2x images, render passes, pipelines and sample masks made as 4x at the driver");
}

void vkb_errata_msaa_imitate(vkb_srv_table *t, vkb_errata_dev *e)
{
    vkb_errata_msaa *m = msaa_get(e);
    if (!m) return;
    m->imi = t->real;
    ERRATA_HOOK(t, vkCreateImage, i_CreateImage);
    ERRATA_HOOK(t, vkCreateRenderPass, i_CreateRenderPass);
    ERRATA_HOOK(t, vkCreateRenderPass2, i_CreateRenderPass2);
    ERRATA_HOOK(t, vkCreateGraphicsPipelines, i_CreateGraphicsPipelines);
    ERRATA_HOOK(t, vkCmdSetRasterizationSamplesEXT, i_CmdSetRasterizationSamplesEXT);
}

void vkb_errata_msaa_destroy(vkb_srv_table *t, vkb_errata_dev *e)
{
    (void)t;
    vkb_errata_msaa *m = e->msaa;
    if (!m) return;
    if (!e->probe && (m->images || m->passes || m->pipelines || m->dyn_samples || m->imi_refused || m->imi_dynamic))
        VKB_INFO("errata: msaa2_as_4: made as 4x: %llu image(s), %llu render pass(es), %llu pipeline(s), %llu dynamic sample count(s), "
                 "%llu sample mask(s) widened, %llu image info(s); imitated: %llu refused, %llu dynamic 2x reached the driver",
                 (unsigned long long)m->images, (unsigned long long)m->passes, (unsigned long long)m->pipelines,
                 (unsigned long long)m->dyn_samples, (unsigned long long)m->masks, (unsigned long long)m->infos,
                 (unsigned long long)m->imi_refused, (unsigned long long)m->imi_dynamic);
    vkb_errata_msaa *exp = m;
    __atomic_compare_exchange_n(&last_msaa, &exp, NULL, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    free(m);
    e->msaa = NULL;
}
