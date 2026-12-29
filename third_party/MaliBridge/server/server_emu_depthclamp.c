/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * depthClamp on a driver without it (VKB_EMU_DEPTH_CLAMP). Mali-G76 on its Vulkan 1.1 drivers
 * (r26p0, and r38p1-01bet0 on the Exynos 9820/9825: Galaxy S10, Note10) has none, and DXVK 1.10.3 -
 * DroidDeck's pick for Vulkan 1.1 GPUs - needs it at every D3D11 feature level: device creation
 * failed down to 9_1. The idea of offering it there came from PR #31 by K11MCH1; this is the
 * bridge's own version, which clamps instead of clipping.
 *
 * D3D11 turns depth clipping off (DXVK: depthClampEnable) for geometry that must stay drawn past
 * the near or far plane: shadow casters between the light and the shadow map's near plane (Unreal's
 * directional shadows), skies and far-plane geometry, and through Zink GL_ARB_depth_clamp's
 * stencil shadow volumes. Drawing such pipelines with clipping loses that geometry (holes in
 * shadows, cut skies). Here the driver gets depthClampEnable off, and the last pre-rasterization
 * stage clamps gl_Position.z into [0, w] (server_emu_shader.c, spirv_depthclamp.c): what lies past a
 * plane is flattened onto it and drawn, at the depth the hardware clamp would give it.
 *
 * How it differs from the hardware's clamp (none of it for geometry wholly past a plane, which is
 * what shadow casters and skies are):
 *  - a triangle that crosses a plane gets the clamped vertices' depths interpolated across it, not
 *    a per-fragment clamp: its coverage is the same, its depth runs straight where the hardware's
 *    would run flat past the plane;
 *  - depth bias is added to the clamped depth, where the hardware adds it first and clamps after:
 *    geometry flattened onto the near plane comes out at the constant bias above it (r * the
 *    constant factor; its slope factor is 0 there), the hardware's at the plane. A depth range of
 *    [0, 1] and a fixed-point depth format clamp the far plane's the same way both ways;
 *  - the depth bounds test reads the stored depth, so it sees what was written either way;
 *    depthBiasClamp is a separate feature and acts on the bias as before.
 *
 * Depth clamp set at record time (VK_EXT_extended_dynamic_state3's DepthClampEnable, kept where the
 * driver has it): the pipeline is made as it is and once more with the clamping stage (a variant,
 * made right after it); vkCmdSetDepthClampEnableEXT is recorded and the driver always gets VK_FALSE;
 * a bind or a set binds the app's pipeline or its variant to match. Both have the same dynamic
 * states, so a rebind keeps everything the app set. Not done for pipeline libraries (clipped), nor
 * where another emulation draws a pipeline through a variant of its own (divisor, polygon mode):
 * that variant is the app's stage, unclamped.
 *
 * Shader objects, module identifiers and the depth-clamp-range extensions are not offered while
 * this is on (vkb_caps.c): each would bypass the rewrite or refine a clamp the driver lacks.
 *
 * VKBRIDGE_EMU_DEPTHCLAMP=0: not emulated, depthClamp not reported (D3D11 through DXVK 1.10.3 then
 * fails as before). VKBRIDGE_FAKE_MISSING=depthclamp imitates such a driver on the host.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <stdlib.h>
#include <string.h>

typedef struct dc_rec {
    VkPipeline p, variant;
    struct dc_rec *next;
} dc_rec;

typedef struct dc_cb {
    VkPipeline app, variant; /* the bound graphics pipeline, if it has a variant */
    VkBool32 on;             /* depthClampEnable as the app set it */
} dc_cb;

typedef struct dc_dev {
    vkb_emu_device *e;
    pthread_mutex_t lock;
    dc_rec *b[256];
    int live;                /* a variant exists: binds look pipelines up */
    uint64_t n_variants, n_sets_on;
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCmdBindPipeline bind;
    PFN_vkCmdSetDepthClampEnableEXT set;
} dc_dev;

static dc_dev *ddev(void)
{
    vkb_emu_device *e = vkb_emu_cur();
    return e ? (dc_dev *)e->dclamp : NULL;
}

static int live(dc_dev *s) { return s && __atomic_load_n(&s->live, __ATOMIC_ACQUIRE); }

static unsigned dh(VkPipeline p)
{
    uint64_t k = (uint64_t)p;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ull;
    return (unsigned)(k >> 56);
}

void vkb_emu_depth_clamp_cb_reset(void *c)
{
    if (c) memset(c, 0, sizeof(dc_cb));
}

void vkb_emu_depth_clamp_created(vkb_emu_device *e, VkDevice device, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci,
                                 VkPipeline p, const vkb_dclamp_info *info)
{
    dc_dev *s = e->dclamp;
    if (!info->dynamic || !p || !s || !s->set) return;
    VkPipelineShaderStageCreateInfo st[8];
    if (ci->stageCount > 8 || info->stage >= ci->stageCount) return;
    memcpy(st, ci->pStages, ci->stageCount * sizeof(st[0]));
    st[info->stage].module = info->module;
    VkGraphicsPipelineCreateInfo v = *ci;
    v.pStages = st;
    v.flags &= ~(VkPipelineCreateFlags)(VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT |
                                        VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT);
    v.basePipelineHandle = VK_NULL_HANDLE;
    v.basePipelineIndex = -1;
    VkPipeline variant = VK_NULL_HANDLE;
    VkResult r = vkb_emu_real()->vkCreateGraphicsPipelines(device, cache, 1, &v, NULL, &variant);
    if (r != VK_SUCCESS || !variant) {
        VKB_WARN("emulation: depthClamp: the clamping variant of pipeline %p failed (%d); it is clipped, not clamped", (void *)p, r);
        return;
    }
    dc_rec *rec = calloc(1, sizeof(*rec));
    if (!rec) {
        vkb_emu_real()->vkDestroyPipeline(device, variant, NULL);
        return;
    }
    rec->p = p;
    rec->variant = variant;
    pthread_mutex_lock(&s->lock);
    rec->next = s->b[dh(p)];
    s->b[dh(p)] = rec;
    s->n_variants++;
    pthread_mutex_unlock(&s->lock);
    __atomic_store_n(&s->live, 1, __ATOMIC_RELEASE);
}

static int find_rec(dc_dev *s, VkPipeline p, dc_rec *out)
{
    pthread_mutex_lock(&s->lock);
    dc_rec *r = s->b[dh(p)];
    while (r && r->p != p) r = r->next;
    if (r) *out = *r;
    pthread_mutex_unlock(&s->lock);
    return r != NULL;
}

static VKAPI_ATTR void VKAPI_CALL dc_DestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks *pAllocator)
{
    dc_dev *s = ddev();
    if (p && live(s)) {
        pthread_mutex_lock(&s->lock);
        dc_rec **pp = &s->b[dh(p)];
        while (*pp && (*pp)->p != p) pp = &(*pp)->next;
        dc_rec *r = *pp;
        if (r) *pp = r->next;
        pthread_mutex_unlock(&s->lock);
        if (r) vkb_emu_real()->vkDestroyPipeline(device, r->variant, NULL);
        free(r);
    }
    s->destroy_pipeline(device, p, pAllocator);
}

static VKAPI_ATTR void VKAPI_CALL dc_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    dc_dev *s = ddev();
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && live(s)) {
        dc_cb *c = vkb_emu_cb_dclamp(s->e, cb, sizeof(dc_cb));
        dc_rec r;
        if (c && find_rec(s, p, &r)) {
            c->app = p;
            c->variant = r.variant;
            if (c->on) p = r.variant;
        } else if (c) {
            /* A pipeline of its own (or another emulation's variant): left as it is. The recorded
             * clamp stays: the app's pipeline bound again finds it. */
            c->app = c->variant = VK_NULL_HANDLE;
        }
    }
    s->bind(cb, bp, p);
}

static VKAPI_ATTR void VKAPI_CALL dc_CmdSetDepthClampEnableEXT(VkCommandBuffer cb, VkBool32 on)
{
    dc_dev *s = ddev();
    s->set(cb, VK_FALSE); /* the driver has no depth clamp */
    if (on) __atomic_add_fetch(&s->n_sets_on, 1, __ATOMIC_RELAXED);
    dc_cb *c = vkb_emu_cb_dclamp(s->e, cb, sizeof(dc_cb));
    if (!c) return;
    VkBool32 was = c->on;
    c->on = on ? VK_TRUE : VK_FALSE;
    if (c->variant && was != c->on) s->bind(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->on ? c->variant : c->app);
}

void vkb_emu_depth_clamp_install(vkb_srv_table *dev)
{
    vkb_emu_device *e = dev->emu;
    if (!(e->flags & VKB_EMU_DEPTH_CLAMP)) return;
    dc_dev *s = calloc(1, sizeof(*s));
    if (!s) return;
    s->e = e;
    pthread_mutex_init(&s->lock, NULL);
    vkb_dispatch *dt = &dev->dt;
    /* Only where depth clamp can be set at record time; static clamps need no wrapper. */
    if (dt->vkCmdSetDepthClampEnableEXT) {
        s->set = dt->vkCmdSetDepthClampEnableEXT;
        s->bind = dt->vkCmdBindPipeline;
        s->destroy_pipeline = dt->vkDestroyPipeline;
        dt->vkCmdSetDepthClampEnableEXT = dc_CmdSetDepthClampEnableEXT;
        dt->vkCmdBindPipeline = dc_CmdBindPipeline;
        dt->vkDestroyPipeline = dc_DestroyPipeline;
    }
    e->dclamp = s;
    VKB_INFO("emulation: depthClamp in the last pre-rasterization stage (the GPU has none)%s",
             s->set ? "; set at record time through pipeline variants" : "");
}

void vkb_emu_depth_clamp_uninstall(vkb_srv_table *dev)
{
    vkb_emu_device *e = dev->emu;
    dc_dev *s = e ? e->dclamp : NULL;
    if (!s) return;
    vkb_dispatch *dt = &dev->dt;
    if (s->set) {
        if (dt->vkCmdSetDepthClampEnableEXT == dc_CmdSetDepthClampEnableEXT) dt->vkCmdSetDepthClampEnableEXT = s->set;
        if (dt->vkCmdBindPipeline == dc_CmdBindPipeline) dt->vkCmdBindPipeline = s->bind;
        if (dt->vkDestroyPipeline == dc_DestroyPipeline) dt->vkDestroyPipeline = s->destroy_pipeline;
    }
    uint64_t clamped, dynamic;
    vkb_emu_shader_depth_clamp_counts(&clamped, &dynamic);
    VKB_INFO("emulation: depthClamp: %llu pipeline(s) clamped in a shader and %llu set at record time in this process; on this "
             "device %llu variant(s), %llu set(s) on",
             (unsigned long long)clamped, (unsigned long long)dynamic, (unsigned long long)s->n_variants,
             (unsigned long long)s->n_sets_on);
    for (int i = 0; i < 256; i++)
        while (s->b[i]) {
            dc_rec *rec = s->b[i];
            s->b[i] = rec->next;
            dev->real.vkDestroyPipeline(dev->device, rec->variant, NULL);
            free(rec);
        }
    pthread_mutex_destroy(&s->lock);
    free(s);
    e->dclamp = NULL;
}

/* ------------------------------------------------------------------ host imitation */

/* VKBRIDGE_FAKE_MISSING=depthclamp (host tests): at the driver boundary, beneath every layer, the
 * desktop driver acts as one without depthClamp - a pipeline or a record-time set that still asks
 * for it is clipped (depthClampEnable taken off), and the server log says so. Without this a leak
 * would be clamped by the desktop GPU and pass every check. */
static struct {
    vkb_srv_table *t;
    PFN_vkCreateGraphicsPipelines create;
    PFN_vkCmdSetDepthClampEnableEXT set;
} imi[16];
static uint64_t imi_leaks;

static int imi_slot(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    for (int i = 0; i < 16 && imi[i].t; i++)
        if (imi[i].t == t) return i;
    return 0;
}

static void imi_leak(const char *what)
{
    uint64_t k = __atomic_add_fetch(&imi_leaks, 1, __ATOMIC_RELAXED);
    if (!(k & (k - 1)))
        VKB_WARN("depthClampEnable reached a driver without depthClamp through %s (imitated: clipped); %llu so far", what,
                 (unsigned long long)k);
}

static VKAPI_ATTR VkResult VKAPI_CALL imi_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                                 const VkGraphicsPipelineCreateInfo *infos,
                                                                 const VkAllocationCallbacks *pAllocator, VkPipeline *pPipelines)
{
    for (uint32_t i = 0; i < n; i++) {
        VkPipelineRasterizationStateCreateInfo *rs = (VkPipelineRasterizationStateCreateInfo *)infos[i].pRasterizationState;
        if (rs && rs->depthClampEnable) {
            imi_leak("vkCreateGraphicsPipelines");
            rs->depthClampEnable = VK_FALSE;
        }
    }
    return imi[imi_slot()].create(device, cache, n, infos, pAllocator, pPipelines);
}

static VKAPI_ATTR void VKAPI_CALL imi_CmdSetDepthClampEnableEXT(VkCommandBuffer cb, VkBool32 on)
{
    if (on) imi_leak("vkCmdSetDepthClampEnableEXT");
    imi[imi_slot()].set(cb, VK_FALSE);
}

void vkb_emu_depth_clamp_imitate_init(vkb_srv_table *t)
{
    if (!vkb_emu_faked("depthclamp") || !t->real.vkCreateGraphicsPipelines || t->real.vkCreateGraphicsPipelines == imi_CreateGraphicsPipelines)
        return;
    for (int i = 0; i < 16; i++)
        if (!imi[i].t || imi[i].t == t) {
            imi[i].create = t->real.vkCreateGraphicsPipelines;
            imi[i].set = t->real.vkCmdSetDepthClampEnableEXT;
            __atomic_store_n(&imi[i].t, t, __ATOMIC_RELEASE);
            if (t->dt.vkCreateGraphicsPipelines == t->real.vkCreateGraphicsPipelines) t->dt.vkCreateGraphicsPipelines = imi_CreateGraphicsPipelines;
            t->real.vkCreateGraphicsPipelines = imi_CreateGraphicsPipelines;
            if (imi[i].set) {
                if (t->dt.vkCmdSetDepthClampEnableEXT == t->real.vkCmdSetDepthClampEnableEXT)
                    t->dt.vkCmdSetDepthClampEnableEXT = imi_CmdSetDepthClampEnableEXT;
                t->real.vkCmdSetDepthClampEnableEXT = imi_CmdSetDepthClampEnableEXT;
            }
            return;
        }
}
