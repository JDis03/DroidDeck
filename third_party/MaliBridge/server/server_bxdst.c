/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The bridge's own catch-all barriers, given their exact destination (VKBRIDGE_BARRIER_EXACT, default on), and a
 * log-only census of every barrier in the game's command buffers (VKBRIDGE_BARRIER_CENSUS=1, default off). 12-08.
 *
 * Why: on Arm's driver a barrier whose DESTINATION is ALL_COMMANDS costs +0.5..0.6 ms per junction in front of a
 * geometry-heavy pass ( T3, Mali-G720 and G925); the X826B a1bench dst-bits row (/207, raw
 * ) found which bits: draw-indirect / index / vertex-input destinations cost as much as
 * ALL (94-101 %), while shader stages, depth tests, colour output and transfer destinations are free (-16..+2 %).
 *
 * Our sites that record ALL_COMMANDS -> ALL_COMMANDS into the game's frame ():
 *   pv_fbloop_split's split with nothing to copy (server_errata_view3d.c), pv_view3d_base's copies (pv3d_copy.c),
 *   the BC pass-sink writeback (server_emu_bcn.c; COUNTED ONLY, kept ALL: no host gate sees it narrowed). Each orders only IMAGE contents: the next user of those is a shader
 *   stage, a depth test, colour output or a transfer, never vertex/index input or an indirect read. So their
 *   destination becomes exactly that image stage set (the same set MLD3D's mb_barrier_exact gives a texture):
 *     vertex (+ tessellation / geometry / task / mesh where the device enabled them), fragment and compute shaders,
 *     early + late fragment tests, colour attachment output, transfer.
 *   An app barrier recorded later chains to it whatever stage the app synchronises from (the image's writers and
 *   readers are all in the set). The SOURCE side stays ALL_COMMANDS (free, T3).
 *   EXCEPT a barrier recorded right before a render pass OBJECT's begin (pv3d's copies before a pass, a split's resume):
 *   that begin may change an attachment's layout (a split's variant starts at finalLayout), ordered through TOP_OF_PIPE only
 *   when the pass has no external dependency, which only ALL_COMMANDS (= TOP_OF_PIPE as a destination) reaches; those keep
 *   ALL_COMMANDS (host SYNC validation 12-08 showed the WRITE_AFTER_READ). Dynamic rendering (DXVK, vkd3d) gets the exact set.
 *   Not narrowed (kept ALL): a device with a queue family that has graphics but no compute (the set must be valid on
 *   every queue our sites record on), and the switches that are off by default (dispatch barrier, WIDEN_CC=2).
 *
 * Census (VKBRIDGE_BARRIER_CENSUS=1, preset key, read at device creation): app barriers (vkCmdPipelineBarrier/2, as the
 * app recorded them) classed by the union of their destination stages: all (ALL_COMMANDS/ALL_GRAPHICS), input
 * (indirect/index/vertex input), transfer, free; and our own by site, with how many still had ALL. One 'barriers:'
 * line per device every 5 s (per frame of the busiest presenting process) and one at the device's end.
 * Test seam (host only): VKBRIDGE_TEST_BX_WRONG=1 narrows our sites to BOTTOM_OF_PIPE (= no wait: must fail the
 * host pixel/validation checks); =src makes the census class by the SOURCE mask (must fail its unit counts).
 */
#include "server_bxdst.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vkb_log.h"
#include "vkb_server.h"

#define BX_IMAGE_DST1                                                                                                     \
    (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | \
     VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |                             \
     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)

typedef struct bx_census {
    uint64_t app[VKB_BX_C_COUNT], app_calls;
    uint64_t ours[VKB_BX_S_COUNT], ours_all[VKB_BX_S_COUNT];
    /* the last window's start */
    uint64_t w_app[VKB_BX_C_COUNT], w_ours[VKB_BX_S_COUNT], w_ours_all[VKB_BX_S_COUNT], w_presents, w_ns;
    uint64_t next_ns;
    int printing;
    int src_seam;
} bx_census;

static bx_census *bx_cen[VKB_MAX_TABLES];
static const char *const sname[VKB_BX_S_COUNT] = {"fbloop", "pv3d", "bcsink", "dispbar", "wcc"};

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int env_int(const char *k, int dflt)
{
    const char *v = vkb_srv_env(k);
    return v && *v ? atoi(v) : dflt;
}

/* the features the device was made with (pEnabledFeatures or the features2 chain) */
static void enabled(const VkDeviceCreateInfo *ci, int *tess, int *gs, int *task, int *mesh)
{
    *tess = *gs = *task = *mesh = 0;
    const VkPhysicalDeviceFeatures *f = ci->pEnabledFeatures;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 && !f) f = &((const VkPhysicalDeviceFeatures2 *)b)->features;
        if (b->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT) {
            const VkPhysicalDeviceMeshShaderFeaturesEXT *m = (const VkPhysicalDeviceMeshShaderFeaturesEXT *)b;
            *task = !!m->taskShader, *mesh = !!m->meshShader;
        }
    }
    if (f) *tess = !!f->tessellationShader, *gs = !!f->geometryShader;
}

void vkb_bx_device_init(vkb_srv_table *t, const VkDeviceCreateInfo *ci)
{
    t->bx_dst = 0;
    t->bx_census = NULL;
    int exact = env_int("VKBRIDGE_BARRIER_EXACT", 1), census = env_int("VKBRIDGE_BARRIER_CENSUS", 0);
    const char *seam = vkb_srv_env("VKBRIDGE_TEST_BX_WRONG");
    const char *why = "VKBRIDGE_BARRIER_EXACT=0";
    if (exact) {
        /* every queue the device has must take the set: a graphics queue family without compute keeps ALL */
        uint32_t nq = 0;
        VkQueueFamilyProperties qf[32];
        if (t->real.vkGetPhysicalDeviceQueueFamilyProperties) {
            t->real.vkGetPhysicalDeviceQueueFamilyProperties(t->physical, &nq, NULL);
            if (nq > 32) nq = 32;
            t->real.vkGetPhysicalDeviceQueueFamilyProperties(t->physical, &nq, qf);
        }
        int ok = nq > 0;
        for (uint32_t i = 0; i < ci->queueCreateInfoCount && ok; i++) {
            uint32_t fam = ci->pQueueCreateInfos[i].queueFamilyIndex;
            if (fam >= nq) ok = 0;
            else if ((qf[fam].queueFlags & VK_QUEUE_GRAPHICS_BIT) && !(qf[fam].queueFlags & VK_QUEUE_COMPUTE_BIT)) ok = 0;
        }
        if (!ok) why = "a graphics queue family without compute";
        else {
            int tess, gs, task, mesh;
            enabled(ci, &tess, &gs, &task, &mesh);
            VkPipelineStageFlags d = BX_IMAGE_DST1;
            if (tess) d |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
            if (gs) d |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
            if (task) d |= VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT;
            if (mesh) d |= VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;
            if (seam && !strcmp(seam, "1")) {
                d = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
                VKB_WARN("barrier exact: TEST SEAM VKBRIDGE_TEST_BX_WRONG=1: our sites wait for nothing (host tests only)");
            }
            t->bx_dst = d;
        }
    }
    if (census) {
        bx_census *c = calloc(1, sizeof(*c));
        if (c) {
            c->src_seam = seam && !strcmp(seam, "src");
            c->w_ns = now_ns();
            c->next_ns = c->w_ns + 5000000000ull;
            t->bx_census = c;
        }
    }
    VKB_INFO("barrier exact: our catch-all barriers' destination %s (0x%x); census %s", t->bx_dst ? "exact" : "ALL_COMMANDS",
             t->bx_dst ? t->bx_dst : (unsigned)VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
             t->bx_census ? "on (VKBRIDGE_BARRIER_CENSUS=1)" : "off");
    if (!t->bx_dst && exact) VKB_INFO("barrier exact: kept ALL_COMMANDS: %s", why);
}

/* the id is known only after the table is registered */
void vkb_bx_device_registered(vkb_srv_table *t)
{
    if (t->bx_census && t->id && t->id < VKB_MAX_TABLES) __atomic_store_n(&bx_cen[t->id], (bx_census *)t->bx_census, __ATOMIC_RELEASE);
}

VkPipelineStageFlags vkb_bx_dst(const vkb_srv_table *t)
{
    return t && t->bx_dst ? t->bx_dst : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
}

static bx_census *cen(uint32_t id)
{
    return id && id < VKB_MAX_TABLES ? __atomic_load_n(&bx_cen[id], __ATOMIC_ACQUIRE) : NULL;
}

int vkb_bx_census_on(uint32_t id) { return cen(id) != NULL; }

int vkb_bx_class1(VkPipelineStageFlags dst)
{
    if (dst & (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT)) return VKB_BX_C_ALL;
    if (dst & (VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT)) return VKB_BX_C_INPUT;
    if (dst & VK_PIPELINE_STAGE_TRANSFER_BIT) return VKB_BX_C_TRANSFER;
    return VKB_BX_C_FREE;
}

static int class2(uint64_t dst)
{
    if (dst & (VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT)) return VKB_BX_C_ALL;
    if (dst & (VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
               VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT))
        return VKB_BX_C_INPUT;
    if (dst & (VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT |
               VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT))
        return VKB_BX_C_TRANSFER;
    return VKB_BX_C_FREE;
}

/* the union of the destination (src: source) stages of every barrier in di */
static uint64_t union2(const VkDependencyInfo *di, int src)
{
    uint64_t u = 0;
    if (!di) return 0;
    for (uint32_t i = 0; i < di->memoryBarrierCount; i++)
        u |= src ? di->pMemoryBarriers[i].srcStageMask : di->pMemoryBarriers[i].dstStageMask;
    for (uint32_t i = 0; i < di->bufferMemoryBarrierCount; i++)
        u |= src ? di->pBufferMemoryBarriers[i].srcStageMask : di->pBufferMemoryBarriers[i].dstStageMask;
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount; i++)
        u |= src ? di->pImageMemoryBarriers[i].srcStageMask : di->pImageMemoryBarriers[i].dstStageMask;
    return u;
}

int vkb_bx_class2(const VkDependencyInfo *di) { return class2(union2(di, 0)); }

static void line(uint32_t id, bx_census *c, const char *what, uint64_t t)
{
    uint64_t presents = 0;
    double tl = 0;
    vkb_report_frames(&presents, &tl);
    uint64_t frames = presents > c->w_presents ? presents - c->w_presents : 0;
    double fr = frames ? (double)frames : 1.0, secs = (double)(t - c->w_ns) / 1e9;
    uint64_t a[VKB_BX_C_COUNT], o[VKB_BX_S_COUNT], oa[VKB_BX_S_COUNT];
    for (int i = 0; i < VKB_BX_C_COUNT; i++) {
        uint64_t v = __atomic_load_n(&c->app[i], __ATOMIC_RELAXED);
        a[i] = v - c->w_app[i], c->w_app[i] = v;
    }
    char ours[256];
    int n = 0;
    ours[0] = 0;
    for (int i = 0; i < VKB_BX_S_COUNT; i++) {
        uint64_t v = __atomic_load_n(&c->ours[i], __ATOMIC_RELAXED), va = __atomic_load_n(&c->ours_all[i], __ATOMIC_RELAXED);
        o[i] = v - c->w_ours[i], oa[i] = va - c->w_ours_all[i];
        c->w_ours[i] = v, c->w_ours_all[i] = va;
        n += snprintf(ours + n, sizeof(ours) - (size_t)n, " %s=%llu(all %llu)", sname[i], (unsigned long long)o[i], (unsigned long long)oa[i]);
    }
    VKB_INFO("barriers: device %u %s s=%.1f frames=%llu app per frame all=%.1f input=%.1f transfer=%.1f free=%.1f (calls %llu) | ours:%s%s",
             id, what, secs, (unsigned long long)frames, a[0] / fr, a[1] / fr, a[2] / fr, a[3] / fr,
             (unsigned long long)(a[0] + a[1] + a[2] + a[3]), ours, c->src_seam ? " | TEST SEAM src" : "");
    c->w_presents = presents, c->w_ns = t;
}

static void tick(uint32_t id, bx_census *c)
{
    uint64_t t = now_ns();
    if (t < __atomic_load_n(&c->next_ns, __ATOMIC_RELAXED)) return;
    if (__atomic_exchange_n(&c->printing, 1, __ATOMIC_ACQUIRE)) return;
    if (t >= c->next_ns) {
        line(id, c, "5s", t);
        __atomic_store_n(&c->next_ns, t + 5000000000ull, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&c->printing, 0, __ATOMIC_RELEASE);
}

void vkb_bx_app1(uint32_t id, VkPipelineStageFlags dst)
{
    bx_census *c = cen(id);
    if (!c) return;
    __atomic_add_fetch(&c->app[vkb_bx_class1(dst)], 1, __ATOMIC_RELAXED);
    tick(id, c);
}

/* sync1's source masks are classed by the caller (wrapper) when the seam is on: see vkb_bx_app1s */
void vkb_bx_app1s(uint32_t id, VkPipelineStageFlags src, VkPipelineStageFlags dst)
{
    bx_census *c = cen(id);
    if (!c) return;
    __atomic_add_fetch(&c->app[vkb_bx_class1(c->src_seam ? src : dst)], 1, __ATOMIC_RELAXED);
    tick(id, c);
}

void vkb_bx_app2(uint32_t id, const VkDependencyInfo *di)
{
    bx_census *c = cen(id);
    if (!c) return;
    __atomic_add_fetch(&c->app[class2(union2(di, c->src_seam))], 1, __ATOMIC_RELAXED);
    tick(id, c);
}

void vkb_bx_ours(uint32_t id, int site, VkPipelineStageFlags dst)
{
    bx_census *c = cen(id);
    if (!c || site < 0 || site >= VKB_BX_S_COUNT) return;
    __atomic_add_fetch(&c->ours[site], 1, __ATOMIC_RELAXED);
    if (vkb_bx_class1(dst) == VKB_BX_C_ALL) __atomic_add_fetch(&c->ours_all[site], 1, __ATOMIC_RELAXED);
}

void vkb_bx_device_destroy(vkb_srv_table *t)
{
    bx_census *c = t->bx_census;
    if (!c) return;
    /* the whole device: from its start */
    for (int i = 0; i < VKB_BX_C_COUNT; i++) c->w_app[i] = 0;
    for (int i = 0; i < VKB_BX_S_COUNT; i++) c->w_ours[i] = c->w_ours_all[i] = 0;
    c->w_presents = 0;
    line(t->id, c, "end (whole device)", now_ns());
    if (t->id && t->id < VKB_MAX_TABLES) __atomic_store_n(&bx_cen[t->id], NULL, __ATOMIC_RELEASE);
    /* not freed: a replay thread may still hold it for a moment; a few hundred bytes per device, census on only */
    t->bx_census = NULL;
}
