/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * recipe_unit: server/server_recipe.c (pipeline recipes) on its own, no GPU. A first "session" records DXVK-like
 * graphics pipelines (dynamic rendering formats, specialization constants, vertex input, blend, a render-pass one with an
 * immutable sampler in its set layout) with the objects they name; a second session makes the same contents under other
 * handles and must find them in the recipe (content ids, not handles); a replay must rebuild create infos whose content
 * ids equal the recorded ones, with every field that changes the compiled code intact. Torn tails, another fingerprint
 * and unseen handles are refused or cut cleanly.
 *   recipe_unit <scratch dir>
 */
#define _GNU_SOURCE
#include "server_recipe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void vkb_log(int level, const char *fmt, ...) { (void)level; (void)fmt; }
uint64_t vkb_remote(const void *h) { return (uint64_t)(uintptr_t)h; } /* as the server has it (server_conn.c) */
int vkb_cb_begin_is_secondary(const VkCommandBufferBeginInfo *s) { (void)s; return 0; } /* (the struct encoders link it) */

static int failures, checks;
static void check(int ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

static const uint32_t vs_code[] = {0x07230203, 0x00010300, 0, 20, 0, 0x11, 1, 0xAAAA0001};
static const uint32_t fs_code[] = {0x07230203, 0x00010300, 0, 30, 0, 0x11, 1, 0xBBBB0002, 7, 8};
static const uint32_t fs2_code[] = {0x07230203, 0x00010300, 0, 31, 0, 0x11, 1, 0xCCCC0003};

typedef struct sess {
    uint64_t vs, fs, fs2, samp, setl, pipel, rp; /* handles of this session */
} sess;

/* the objects of one session, under handles from base */
static void make_objects(vkb_rcp *r, sess *s, uint64_t base)
{
    s->vs = base + 1, s->fs = base + 2, s->fs2 = base + 3, s->samp = base + 4, s->setl = base + 5, s->pipel = base + 6, s->rp = base + 7;
    check(vkb_rcp_module(r, s->vs, vs_code, sizeof(vs_code)) != 0, "vs module recorded");
    check(vkb_rcp_module(r, s->fs, fs_code, sizeof(fs_code)) != 0, "fs module recorded");
    check(vkb_rcp_module(r, s->fs2, fs2_code, sizeof(fs2_code)) != 0, "fs2 module recorded");
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR, sci.maxLod = 4.0f, sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkb_rcp_sampler(r, s->samp, &sci) != 0, "immutable sampler recorded");
    VkSampler imm[1] = {(VkSampler)(uintptr_t)s->samp};
    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, imm},
    };
    VkDescriptorSetLayoutCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, b};
    check(vkb_rcp_set_layout(r, s->setl, &dci) != 0, "set layout recorded");
    VkDescriptorSetLayout sl[1] = {(VkDescriptorSetLayout)(uintptr_t)s->setl};
    VkPushConstantRange pc = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, sl, 1, &pc};
    check(vkb_rcp_pipe_layout(r, s->pipel, &pci) != 0, "pipeline layout recorded");
    VkAttachmentDescription att = {0, VK_FORMAT_B8G8R8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                   VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ref, NULL, NULL, 0, NULL};
    VkRenderPassCreateInfo rci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &sub, 0, NULL};
    check(vkb_rcp_render_pass(r, s->rp, &rci) != 0, "render pass recorded");
}

/* One pipeline: variant 0 = dynamic rendering + spec constants, 1 = same but another blend, 2 = the render-pass one,
 * 3 = variant 0 with another spec constant value */
typedef struct gfx_store {
    VkPipelineShaderStageCreateInfo st[2];
    VkSpecializationMapEntry me[2];
    uint32_t spec[2];
    VkSpecializationInfo si;
    VkVertexInputBindingDescription vb;
    VkVertexInputAttributeDescription va[2];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkDynamicState dyn[3];
    VkPipelineDynamicStateCreateInfo dy;
    VkFormat cf[1];
    VkPipelineRenderingCreateInfo rend;
    VkGraphicsPipelineCreateInfo ci;
} gfx_store;

static const VkGraphicsPipelineCreateInfo *make_gfx(gfx_store *g, const sess *s, int variant)
{
    memset(g, 0, sizeof(*g));
    g->me[0] = (VkSpecializationMapEntry){0, 0, 4};
    g->me[1] = (VkSpecializationMapEntry){7, 4, 4};
    g->spec[0] = 3, g->spec[1] = variant == 3 ? 0x55 : 0x44;
    g->si = (VkSpecializationInfo){2, g->me, sizeof(g->spec), g->spec};
    g->st[0] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT,
                                                 (VkShaderModule)(uintptr_t)s->vs, "main", NULL};
    g->st[1] = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                 (VkShaderModule)(uintptr_t)(variant == 2 ? s->fs2 : s->fs), "main", &g->si};
    g->vb = (VkVertexInputBindingDescription){0, 24, VK_VERTEX_INPUT_RATE_VERTEX};
    g->va[0] = (VkVertexInputAttributeDescription){0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
    g->va[1] = (VkVertexInputAttributeDescription){1, 0, VK_FORMAT_R8G8B8A8_UNORM, 12};
    g->vi = (VkPipelineVertexInputStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, 1, &g->vb, 2, g->va};
    g->ia = (VkPipelineInputAssemblyStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    g->vp = (VkPipelineViewportStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    g->rs = (VkPipelineRasterizationStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    g->rs.cullMode = VK_CULL_MODE_BACK_BIT, g->rs.lineWidth = 1.0f;
    g->ms = (VkPipelineMultisampleStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    g->ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    g->ds = (VkPipelineDepthStencilStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    g->ds.depthTestEnable = VK_TRUE, g->ds.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    g->cba.colorWriteMask = 0xF;
    if (variant == 1) {
        g->cba.blendEnable = VK_TRUE;
        g->cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, g->cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    }
    g->cb = (VkPipelineColorBlendStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    g->cb.attachmentCount = 1, g->cb.pAttachments = &g->cba;
    g->dyn[0] = VK_DYNAMIC_STATE_VIEWPORT, g->dyn[1] = VK_DYNAMIC_STATE_SCISSOR, g->dyn[2] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
    g->dy = (VkPipelineDynamicStateCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 3, g->dyn};
    g->cf[0] = VK_FORMAT_R16G16B16A16_SFLOAT;
    g->rend = (VkPipelineRenderingCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, g->cf,
                                              VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
    g->ci = (VkGraphicsPipelineCreateInfo){VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    g->ci.pNext = variant == 2 ? NULL : &g->rend;
    g->ci.stageCount = 2, g->ci.pStages = g->st;
    g->ci.pVertexInputState = &g->vi, g->ci.pInputAssemblyState = &g->ia, g->ci.pViewportState = &g->vp;
    g->ci.pRasterizationState = &g->rs, g->ci.pMultisampleState = &g->ms, g->ci.pDepthStencilState = &g->ds;
    g->ci.pColorBlendState = &g->cb, g->ci.pDynamicState = &g->dy;
    g->ci.layout = (VkPipelineLayout)(uintptr_t)s->pipel;
    g->ci.renderPass = variant == 2 ? (VkRenderPass)(uintptr_t)s->rp : VK_NULL_HANDLE;
    g->ci.basePipelineIndex = -1;
    return &g->ci;
}

/* ---- the replay's fake driver: handles are made up, create infos checked */
typedef struct rep {
    uint64_t next;
    int made[VKB_RCP_KINDS], dropped;
    uint64_t gfx_ids[16];
    int ngfx;
    int spec_ok, fmt_ok, va_ok, imm_ok, rp_ok, code_ok;
    /* handle -> content id, for re-deriving the GFX ids */
    uint64_t h[64], id[64];
    int nh;
} rep;

static int inline_ok;
static uint64_t rep_id(rep *p, uint64_t h)
{
    for (int i = 0; i < p->nh; i++)
        if (p->h[i] == h) return p->id[i];
    return 0;
}

static uint64_t rep_make(void *u, int kind, uint64_t id, const void *ci, const uint32_t *code, size_t size)
{
    rep *p = u;
    if (kind <= 0 || kind >= VKB_RCP_KINDS) return 0;
    p->made[kind]++;
    uint64_t h = 0x900000 + ++p->next;
    if (kind == VKB_RCP_CODE)
        p->code_ok += (size == sizeof(vs_code) && !memcmp(code, vs_code, size)) || (size == sizeof(fs_code) && !memcmp(code, fs_code, size)) ||
                      (size == sizeof(fs2_code) && !memcmp(code, fs2_code, size));
    if (kind == VKB_RCP_SETL) {
        const VkDescriptorSetLayoutCreateInfo *d = ci;
        p->imm_ok += d->bindingCount == 2 && d->pBindings[1].pImmutableSamplers && rep_id(p, (uint64_t)(uintptr_t)d->pBindings[1].pImmutableSamplers[0]) != 0;
    }
    if (kind == VKB_RCP_RP) {
        const VkRenderPassCreateInfo *r = ci;
        p->rp_ok += r->attachmentCount == 1 && r->pAttachments[0].format == VK_FORMAT_B8G8R8A8_UNORM && r->subpassCount == 1 &&
                    r->pSubpasses[0].colorAttachmentCount == 1 && r->pSubpasses[0].pColorAttachments[0].layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    if (kind == VKB_RCP_GFX) {
        const VkGraphicsPipelineCreateInfo *g = ci;
        uint64_t mids[8] = {0};
        for (uint32_t i = 0; i < g->stageCount && i < 8; i++) mids[i] = rep_id(p, (uint64_t)(uintptr_t)g->pStages[i].module);
        uint64_t gid = vkb_rcp_gfx_id_raw(g, mids, rep_id(p, (uint64_t)(uintptr_t)g->layout), g->renderPass ? rep_id(p, (uint64_t)(uintptr_t)g->renderPass) : 0);
        if (p->ngfx < 16) p->gfx_ids[p->ngfx++] = gid;
        for (const VkBaseInStructure *b = g->stageCount == 2 ? g->pStages[1].pNext : NULL; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                const VkShaderModuleCreateInfo *m = (const void *)b;
                inline_ok += !g->pStages[1].module && ((m->codeSize == sizeof(fs_code) && !memcmp(m->pCode, fs_code, m->codeSize)) ||
                                                       (m->codeSize == 16384 && m->pCode[7] == 0xDDDD0004u));
            }
        const VkSpecializationInfo *si = g->stageCount == 2 ? g->pStages[1].pSpecializationInfo : NULL;
        if (si && si->mapEntryCount == 2 && si->dataSize == 8 && si->pMapEntries[1].constantID == 7) p->spec_ok++;
        for (const VkBaseInStructure *b = g->pNext; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                const VkPipelineRenderingCreateInfo *rr = (const void *)b;
                p->fmt_ok += rr->colorAttachmentCount == 1 && rr->pColorAttachmentFormats[0] == VK_FORMAT_R16G16B16A16_SFLOAT &&
                             rr->depthAttachmentFormat == VK_FORMAT_D32_SFLOAT;
            }
        const VkPipelineVertexInputStateCreateInfo *vi = g->pVertexInputState;
        p->va_ok += vi && vi->vertexAttributeDescriptionCount == 2 && vi->pVertexAttributeDescriptions[1].offset == 12 && vi->pVertexBindingDescriptions[0].stride == 24;
        return 1; /* the pipeline is not kept */
    }
    if (p->nh < 64) p->h[p->nh] = h, p->id[p->nh++] = id;
    return h;
}

static void rep_drop(void *u, int kind, uint64_t handle)
{
    (void)kind, (void)handle;
    ((rep *)u)->dropped++;
}

/* replay2's want(): skip everything (0), stop at the second (-1 then), or take all */
static int want_mode, want_calls;
static uint64_t want_skip_id;
static int rep_want(void *u, uint64_t id)
{
    (void)u;
    want_calls++;
    if (want_mode == 1) return 0;
    if (want_mode == 2) return want_calls >= 2 ? -1 : 1;
    if (want_mode == 3) return id != want_skip_id;
    return 1;
}

int main(int argc, char **argv)
{
    char dir[512], path[600], why[256];
    snprintf(dir, sizeof(dir), "%s", argc > 1 ? argv[1] : "/tmp");
    snprintf(path, sizeof(path), "%s/recipe_unit-%d.vkrcp", dir, (int)getpid());
    unlink(path);
    const uint64_t FP = 0xD1A5C0DE00030101ull;

    /* ---- session 1: record */
    vkb_rcp *r = vkb_rcp_open(path, FP, why, sizeof(why));
    check(r != NULL, "open a new recipe");
    if (!r) {
        printf("FAILED: %d of %d steps (%s)\n", failures, checks, why);
        return 1;
    }
    sess s1;
    make_objects(r, &s1, 0x1000);
    gfx_store g;
    uint64_t id0 = 0, id1 = 0, id2 = 0, id0b = 0, id3 = 0;
    check(vkb_rcp_gfx(r, make_gfx(&g, &s1, 0), &id0) == 1, "pipeline 0 recorded");
    check(vkb_rcp_gfx(r, make_gfx(&g, &s1, 1), &id1) == 1, "pipeline 1 (other blend) recorded");
    check(vkb_rcp_gfx(r, make_gfx(&g, &s1, 2), &id2) == 1, "pipeline 2 (render pass, immutable sampler) recorded");
    check(vkb_rcp_gfx(r, make_gfx(&g, &s1, 0), &id0b) == 0 && id0b == id0, "pipeline 0 again: already in the recipe");
    check(vkb_rcp_gfx(r, make_gfx(&g, &s1, 3), &id3) == 1 && id3 != id0, "another spec constant value is another pipeline");
    check(id0 != id1 && id1 != id2 && id0 != id2, "distinct pipelines have distinct ids");
    /* a module the recorder never saw: refused, nothing written */
    sess bad = s1;
    bad.fs = 0xDEAD;
    check(vkb_rcp_gfx(r, make_gfx(&g, &bad, 0), NULL) == -1, "unseen module handle refused");
    /* a destroyed module's handle is forgotten (drivers reuse handles) */
    vkb_rcp_forget(r, s1.fs2);
    check(vkb_rcp_gfx(r, make_gfx(&g, &s1, 2), NULL) == -1, "forgotten module handle refused");
    vkb_rcp_stats st;
    vkb_rcp_get_stats(r, &st);
    check(st.records[VKB_RCP_CODE] == 3, "each module's code written once");
    check(st.records[VKB_RCP_GFX] == 4, "4 graphics records");
    check(st.records[VKB_RCP_SAMPLER] == 1 && st.records[VKB_RCP_SETL] == 1 && st.records[VKB_RCP_PIPEL] == 1 && st.records[VKB_RCP_RP] == 1,
          "sampler, set layout, pipeline layout, render pass once each");
    check(st.gfx_refused == 2, "2 refused");
    vkb_rcp_close(r);

    /* ---- session 2: same contents, other handles -> found by content */
    r = vkb_rcp_open(path, FP, why, sizeof(why));
    check(r != NULL, "reopen");
    if (r) {
        sess s2;
        make_objects(r, &s2, 0x77000);
        uint64_t x = 0;
        check(vkb_rcp_gfx(r, make_gfx(&g, &s2, 1), &x) == 0 && x == id1, "session 2: pipeline 1 under new handles is known");
        check(vkb_rcp_gfx(r, make_gfx(&g, &s2, 2), &x) == 0 && x == id2, "session 2: pipeline 2 under new handles is known");
        vkb_rcp_get_stats(r, &st);
        check(st.written == 0, "session 2 wrote nothing (all known)");
        check(st.records[VKB_RCP_GFX] == 4 && st.records[VKB_RCP_CODE] == 3, "session 2 loaded the counts");
        vkb_rcp_close(r);
    }

    /* ---- replay into a fake driver */
    rep p;
    memset(&p, 0, sizeof(p));
    uint64_t skipped = 99;
    long made = vkb_rcp_replay(path, FP, rep_make, rep_drop, &p, &skipped);
    check(made == 4 && skipped == 0, "replay made the 4 graphics records");
    check(p.made[VKB_RCP_CODE] == 3 && p.code_ok == 3, "replay: modules made with their exact code");
    check(p.imm_ok == 1, "replay: set layout names the made immutable sampler");
    check(p.rp_ok == 1, "replay: render pass intact");
    check(p.spec_ok == 4, "replay: specialization constants intact");
    check(p.fmt_ok == 3, "replay: dynamic rendering formats intact");
    check(p.va_ok == 4, "replay: vertex input intact");
    int same = p.ngfx == 4;
    uint64_t want[4] = {id0, id1, id2, id3};
    for (int i = 0; same && i < 4; i++) same = p.gfx_ids[i] == want[i];
    check(same, "replay: rebuilt create infos have the recorded content ids, in order");
    check(p.dropped == p.made[VKB_RCP_CODE] + p.made[VKB_RCP_SAMPLER] + p.made[VKB_RCP_SETL] + p.made[VKB_RCP_PIPEL] + p.made[VKB_RCP_RP],
          "replay: every object it made dropped at the end");
    check(vkb_rcp_replay(path, FP ^ 1, rep_make, rep_drop, &p, NULL) == -1, "replay refuses a file of another fingerprint");

    /* ---- replay2 (the server's): objects only for wanted records, a stop, the keep limit */
    {
        vkb_rcp_replay_ops ops = {rep_make, rep_drop, rep_want, 0};
        vkb_rcp_replay_stats rs;
        memset(&p, 0, sizeof(p));
        want_mode = 1, want_calls = 0;
        check(vkb_rcp_replay2(path, FP, &ops, &p, &rs) == 0 && rs.unwanted == 4 && rs.gfx == 4, "replay2: none wanted, none made");
        check(p.made[VKB_RCP_CODE] + p.made[VKB_RCP_SAMPLER] + p.made[VKB_RCP_SETL] + p.made[VKB_RCP_PIPEL] + p.made[VKB_RCP_RP] == 0,
              "replay2: no object made for unwanted records");
        memset(&p, 0, sizeof(p));
        want_mode = 2, want_calls = 0;
        check(vkb_rcp_replay2(path, FP, &ops, &p, &rs) == 1 && rs.stopped, "replay2: want() -1 stops after the first");
        check(p.made[VKB_RCP_RP] == 0 && p.made[VKB_RCP_CODE] == 2, "replay2: the stopped run made only the first one's objects");
        check(p.dropped == p.made[VKB_RCP_CODE] + p.made[VKB_RCP_SAMPLER] + p.made[VKB_RCP_SETL] + p.made[VKB_RCP_PIPEL], "replay2: stopped run dropped what it made");
        memset(&p, 0, sizeof(p));
        want_mode = 3, want_calls = 0, want_skip_id = id2;
        check(vkb_rcp_replay2(path, FP, &ops, &p, &rs) == 3 && rs.unwanted == 1, "replay2: one skipped by id, 3 made");
        check(p.made[VKB_RCP_RP] == 0 && p.made[VKB_RCP_CODE] == 2, "replay2: the skipped one's render pass and module never made");
        memset(&p, 0, sizeof(p));
        want_mode = 0;
        ops.keep_max = 1;
        check(vkb_rcp_replay2(path, FP, &ops, &p, &rs) == 4 && rs.drops > 0, "replay2: keep_max 1: all 4 made, objects dropped between");
        int same2 = p.ngfx == 4;
        for (int i = 0; same2 && i < 4; i++) same2 = p.gfx_ids[i] == want[i];
        check(same2, "replay2: after drops the objects made again give the same content ids");
        check(p.dropped == p.made[VKB_RCP_CODE] + p.made[VKB_RCP_SAMPLER] + p.made[VKB_RCP_SETL] + p.made[VKB_RCP_PIPEL] + p.made[VKB_RCP_RP],
              "replay2: keep_max: every object made was dropped once");
    }
    /* ---- inline code (DXVK with maintenance5: VkShaderModuleCreateInfo in the stage's pNext): one CODE record per content, the
     * pipeline record carries a stand-in, the replay puts the exact code back inline */
    {
        char ip[640];
        snprintf(ip, sizeof(ip), "%s.inl", path);
        unlink(ip);
        vkb_rcp *l = vkb_rcp_open(ip, FP, why, sizeof(why));
        check(l != NULL, "open an inline-code recipe");
        if (l) {
            sess si;
            make_objects(l, &si, 0x9000);
            vkb_rcp_stats s0, s1;
            vkb_rcp_get_stats(l, &s0);
            VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(fs_code), fs_code};
            static const uint32_t fs3_code[4096] = {0x07230203, 0x00010300, 0, 40, 0, 0x11, 1, 0xDDDD0004};
            VkShaderModuleCreateInfo smci3 = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(fs3_code), fs3_code};
            uint64_t ia = 0, ib = 0, ic = 0;
            const VkGraphicsPipelineCreateInfo *gc = make_gfx(&g, &si, 0);
            g.st[1].module = VK_NULL_HANDLE, g.st[1].pNext = &smci;
            check(vkb_rcp_gfx(l, gc, &ia) == 1, "inline: a pipeline with the fragment code inline recorded");
            gc = make_gfx(&g, &si, 1);
            g.st[1].module = VK_NULL_HANDLE, g.st[1].pNext = &smci3;
            check(vkb_rcp_gfx(l, gc, &ib) == 1, "inline: another with other inline code recorded");
            gc = make_gfx(&g, &si, 3);
            g.st[1].module = VK_NULL_HANDLE, g.st[1].pNext = &smci3;
            check(vkb_rcp_gfx(l, gc, &ic) == 1 && ic != ib, "inline: the same inline code, another spec value: another pipeline");
            vkb_rcp_get_stats(l, &s1);
            check(s1.records[VKB_RCP_CODE] == s0.records[VKB_RCP_CODE] + 1, "inline: the code already recorded as a module is not again; the new code once");
            printf("inline: +%llu bytes for 3 pipelines + one 16 KB code (a copy per pipeline would add 32 KB)\n", (unsigned long long)(s1.bytes - s0.bytes));
            check(s1.bytes - s0.bytes < 3 * 1400 + sizeof(fs3_code) + 64, "inline: pipeline records carry no copy of the code");
            vkb_rcp_close(l);
            rep q;
            memset(&q, 0, sizeof(q));
            inline_ok = 0;
            check(vkb_rcp_replay(ip, FP, rep_make, rep_drop, &q, NULL) == 3, "inline: replay made the 3");
            check(inline_ok == 3, "inline: each replayed stage has its exact code inline again");
        }
        unlink(ip);
    }

    /* ---- the file's limit: past it nothing more is recorded, refused cleanly */
    {
        char lp[640];
        snprintf(lp, sizeof(lp), "%s.lim", path);
        unlink(lp);
        vkb_rcp *l = vkb_rcp_open(lp, FP, why, sizeof(why));
        check(l != NULL, "open a limited recipe");
        if (l) {
            vkb_rcp_set_max(l, 200);
            sess sl;
            sl.vs = 0x31, sl.fs = 0x32;
            vkb_rcp_module(l, sl.vs, vs_code, sizeof(vs_code));                /* 16 + 24 + 32 */
            uint64_t big = vkb_rcp_module(l, sl.fs, fs_code, sizeof(fs_code)); /* + 24 + 40 = 136 */
            static uint32_t huge[64] = {0x07230203};
            uint64_t over = vkb_rcp_module(l, 0x33, huge, sizeof(huge)); /* + 24 + 256: over 200 */
            vkb_rcp_get_stats(l, &st);
            check(big != 0 && over == 0 && st.full && st.records[VKB_RCP_CODE] == 2 && st.bytes <= 200, "limit: the record past it refused, said full");
            vkb_rcp_close(l);
            l = vkb_rcp_open(lp, FP, why, sizeof(why));
            if (l) {
                vkb_rcp_get_stats(l, &st);
                check(st.records[VKB_RCP_CODE] == 2 && st.dropped_bytes == 0, "limit: the file holds the 2 whole records, nothing torn");
                check(vkb_rcp_loaded(l, big) && !vkb_rcp_loaded(l, 12345), "loaded(): a record of the file is known as another session's");
                vkb_rcp_close(l);
            }
        }
        unlink(lp);
    }

    /* ---- a torn tail (killed mid-write): cut at the last whole record */
    struct stat sb;
    if (stat(path, &sb) == 0) {
        check(truncate(path, sb.st_size - 5) == 0, "tear the tail");
        r = vkb_rcp_open(path, FP, why, sizeof(why));
        check(r != NULL, "reopen torn");
        if (r) {
            vkb_rcp_get_stats(r, &st);
            check(st.records[VKB_RCP_GFX] == 3 && st.dropped_bytes > 0, "torn: last graphics record dropped, rest kept");
            sess s3;
            make_objects(r, &s3, 0x5000);
            check(vkb_rcp_gfx(r, make_gfx(&g, &s3, 3), NULL) == 1, "torn: the dropped one records again");
            vkb_rcp_close(r);
            memset(&p, 0, sizeof(p));
            check(vkb_rcp_replay(path, FP, rep_make, rep_drop, &p, NULL) == 4, "torn then appended: replay finds 4");
        }
    }
    /* ---- another fingerprint: set aside, new file */
    r = vkb_rcp_open(path, FP + 2, why, sizeof(why));
    check(r != NULL, "open with another fingerprint");
    if (r) {
        vkb_rcp_get_stats(r, &st);
        check(st.records[VKB_RCP_GFX] == 0, "another fingerprint starts empty");
        vkb_rcp_close(r);
    }
    char old[640];
    snprintf(old, sizeof(old), "%s.old", path);
    check(access(old, F_OK) == 0, "the old fingerprint's file set aside as .old");
    unlink(path);
    unlink(old);
    if (failures) {
        printf("FAILED: %d of %d steps\n", failures, checks);
        return 1;
    }
    printf("OK: %d steps\n", checks);
    return 0;
}
