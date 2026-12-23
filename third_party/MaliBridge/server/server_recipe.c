/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Pipeline recipes (prototype of the recording, the file and the replay's rebuild - not hooked into the server yet,
 * see server_recipe_layer.c).
 *
 * Mali has no VK_EXT_graphics_pipeline_library, so DXVK compiles each new pipeline in full at its first draw, on the game's
 * thread (~90 ms a pipeline on the G720 tablet in Overwatch, bursts to 1 s). The persistent cache (server_pcache.c) takes the
 * repeats away; a recipe takes the FIRST compiles away: every graphics create info the server sees is recorded, with the
 * objects it names (shader code, set and pipeline layouts, immutable samplers, render passes), by CONTENT, so that a
 * recipe made in one process - another session, another device - can be compiled ahead in the background of a new one,
 * and the game's own create later finds it in the driver's cache.
 *
 * Ids: every record's id is a 64-bit hash of what changes the compiled code (a semantic hash, field by field: the wire
 * encoding copies structs raw, pointer values and padding included, so its bytes are not the same for the same content).
 * An object's id goes into the ids of what names it (a pipeline hashes its layout's id, a layout its set layouts' ids), so
 * equal contents under other handles - every new session - have equal ids, and a record is written once per file.
 * Records are the wire encoding (vkb_enc_*) of the create info with every handle replaced by its id; the replay decodes
 * them (vkb_dec_*) and puts back the handles of what it made.
 *
 * File: "VKBRCP01", u64 fingerprint (what the create infos depend on besides the game: the translator build, the bridge's
 * exposed features), then records: u32 kind, u32 length, u64 id, u64 check (hash of the payload), payload, padding to 8.
 * Records are only appended, objects before what names them; a torn tail (a killed process) is cut at the open. A file of
 * another fingerprint is set aside as <name>.old.
 *
 * Not recorded (-1 / 0, counted): a create naming a handle never seen here, a pipeline-library link, a sampler with a YCbCr
 * conversion. pNext structures this file does not know are hashed by type only (two creates that differ only there share
 * a record: a missed warm-up, never a wrong pipeline - the game still makes its own).
 */
#define _GNU_SOURCE
#include "server_recipe.h"
#include "vkb_wire.h"
#include "vkb_gen.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RCP_MAGIC "VKBRCP01"
#define RCP_HDR 16u
#define RCP_RHDR 24u
#define RCP_MAX_REC (64u << 20) /* a record over this is taken as a torn/garbage length */

/* ------------------------------------------------------------------ hashing */
#define H_OFF 0xcbf29ce484222325ull
static uint64_t hmix(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
static uint64_t hval(uint64_t h, uint64_t v) { return hmix(h, &v, sizeof(v)); }
static uint64_t hstr(uint64_t h, const char *s) { return s ? hmix(h, s, strlen(s) + 1) : hval(h, 0); }
#define HSPAN(h, ptr, first, last) hmix((h), &(ptr)->first, offsetof(__typeof__(*(ptr)), last) + sizeof((ptr)->last) - offsetof(__typeof__(*(ptr)), first))
#define HARR(h, p, n) ((p) ? hmix((h), (p), (size_t)(n) * sizeof(*(p))) : hval((h), 0))

/* pNext structures without pointers after their header: hashed whole */
static int plain_struct(VkStructureType t)
{
    switch (t) {
    case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO:
    case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO:
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT:
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT:
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT:
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO:
    case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT:
    case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT:
    case VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT:
    case VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_ADVANCED_STATE_CREATE_INFO_EXT:
    case VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO:
    case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO:
    case VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO:
    case VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT:
    case VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT:
        return 1;
    default:
        return 0;
    }
}

static uint64_t hchain(uint64_t h, const void *pNext)
{
    for (const VkBaseInStructure *b = pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) continue; /* output only */
        h = hval(h, (uint64_t)b->sType);
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
            const VkPipelineRenderingCreateInfo *r = (const void *)b;
            h = hval(h, r->viewMask);
            h = hval(h, r->colorAttachmentCount);
            h = HARR(h, r->pColorAttachmentFormats, r->colorAttachmentCount);
            h = hval(h, (uint64_t)r->depthAttachmentFormat << 32 | r->stencilAttachmentFormat);
        } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO) {
            const VkPipelineVertexInputDivisorStateCreateInfo *d = (const void *)b;
            h = hval(h, d->vertexBindingDivisorCount);
            h = HARR(h, d->pVertexBindingDivisors, d->vertexBindingDivisorCount);
        } else if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT) {
            const VkPipelineColorWriteCreateInfoEXT *c = (const void *)b;
            h = hval(h, c->attachmentCount);
            h = HARR(h, c->pColorWriteEnables, c->attachmentCount);
        } else if (b->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) {
            const VkDescriptorSetLayoutBindingFlagsCreateInfo *f = (const void *)b;
            h = hval(h, f->bindingCount);
            h = HARR(h, f->pBindingFlags, f->bindingCount);
        } else if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *m = (const void *)b;
            h = hval(h, m->codeSize);
            if (m->pCode) h = hmix(h, m->pCode, m->codeSize);
        } else if (plain_struct(b->sType)) {
            size_t n = vkb_struct_size(b->sType);
            if (n > sizeof(VkBaseInStructure)) h = hmix(h, (const uint8_t *)b + sizeof(VkBaseInStructure), n - sizeof(VkBaseInStructure));
        }
        /* else: by type only (see the top) */
    }
    return h;
}

static uint64_t code_id(const uint32_t *code, size_t size) { return hval(hmix(hval(H_OFF, 0x636f6465u), code, size), size) | 1; }

static uint64_t hstage(uint64_t h, const VkPipelineShaderStageCreateInfo *s, uint64_t mod_id)
{
    h = hval(h, s->flags);
    h = hval(h, s->stage);
    h = hval(h, mod_id);
    h = hstr(h, s->pName);
    h = hchain(h, s->pNext);
    const VkSpecializationInfo *si = s->pSpecializationInfo;
    if (si) {
        h = hval(h, si->mapEntryCount);
        h = HARR(h, si->pMapEntries, si->mapEntryCount);
        h = hval(h, si->dataSize);
        if (si->pData) h = hmix(h, si->pData, si->dataSize);
    } else {
        h = hval(h, ~0ull);
    }
    return h;
}

uint64_t vkb_rcp_gfx_id_raw(const VkGraphicsPipelineCreateInfo *ci, const uint64_t *mod_ids, uint64_t layout_id, uint64_t rp_id)
{
    uint64_t h = hval(H_OFF, 0x676678u);
    h = hval(h, ci->flags & ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT);
    h = hval(h, ci->stageCount);
    for (uint32_t i = 0; ci->pStages && i < ci->stageCount; i++) h = hstage(h, &ci->pStages[i], mod_ids ? mod_ids[i] : 0);
    const VkPipelineVertexInputStateCreateInfo *vi = ci->pVertexInputState;
    if (vi) {
        h = hval(h, vi->flags);
        h = hval(h, vi->vertexBindingDescriptionCount);
        h = HARR(h, vi->pVertexBindingDescriptions, vi->vertexBindingDescriptionCount);
        h = hval(h, vi->vertexAttributeDescriptionCount);
        h = HARR(h, vi->pVertexAttributeDescriptions, vi->vertexAttributeDescriptionCount);
        h = hchain(h, vi->pNext);
    } else h = hval(h, 1);
    if (ci->pInputAssemblyState) h = hchain(HSPAN(h, ci->pInputAssemblyState, flags, primitiveRestartEnable), ci->pInputAssemblyState->pNext);
    else h = hval(h, 2);
    if (ci->pTessellationState) h = hchain(HSPAN(h, ci->pTessellationState, flags, patchControlPoints), ci->pTessellationState->pNext);
    else h = hval(h, 3);
    const VkPipelineViewportStateCreateInfo *vp = ci->pViewportState;
    if (vp) {
        h = hval(h, vp->flags);
        h = hval(h, (uint64_t)vp->viewportCount << 32 | vp->scissorCount);
        h = HARR(h, vp->pViewports, vp->pViewports ? vp->viewportCount : 0); /* static ones (NULL when dynamic) */
        h = HARR(h, vp->pScissors, vp->pScissors ? vp->scissorCount : 0);
        h = hchain(h, vp->pNext);
    } else h = hval(h, 4);
    if (ci->pRasterizationState) h = hchain(HSPAN(h, ci->pRasterizationState, flags, lineWidth), ci->pRasterizationState->pNext);
    else h = hval(h, 5);
    const VkPipelineMultisampleStateCreateInfo *ms = ci->pMultisampleState;
    if (ms) {
        h = HSPAN(h, ms, flags, minSampleShading);
        h = hval(h, ms->pSampleMask ? ms->pSampleMask[0] : ~0u);
        h = HSPAN(h, ms, alphaToCoverageEnable, alphaToOneEnable);
        h = hchain(h, ms->pNext);
    } else h = hval(h, 6);
    if (ci->pDepthStencilState) h = hchain(HSPAN(h, ci->pDepthStencilState, flags, maxDepthBounds), ci->pDepthStencilState->pNext);
    else h = hval(h, 7);
    const VkPipelineColorBlendStateCreateInfo *cb = ci->pColorBlendState;
    if (cb) {
        h = HSPAN(h, cb, flags, attachmentCount);
        h = HARR(h, cb->pAttachments, cb->attachmentCount);
        h = hmix(h, cb->blendConstants, sizeof(cb->blendConstants));
        h = hchain(h, cb->pNext);
    } else h = hval(h, 8);
    const VkPipelineDynamicStateCreateInfo *ds = ci->pDynamicState;
    if (ds) h = HARR(hval(h, ds->dynamicStateCount), ds->pDynamicStates, ds->dynamicStateCount);
    else h = hval(h, 9);
    h = hval(h, layout_id);
    h = hval(h, rp_id);
    h = hval(h, ci->subpass);
    h = hchain(h, ci->pNext);
    return h | 1;
}

/* ------------------------------------------------------------------ a u64 -> u64 map (open addressing, tombstones) */
typedef struct umap {
    uint64_t *k, *v;
    size_t cap, n, used; /* used: live + tombstones */
} umap;
#define UM_EMPTY 0ull
#define UM_TOMB 0xFFFFFFFFFFFFFFFFull

static size_t um_slot(uint64_t k, size_t cap) { return (size_t)((k ^ k >> 31) * 0x9E3779B97F4A7C15ull >> 11) & (cap - 1); }

static int um_grow(umap *m)
{
    size_t nc = m->cap ? m->cap * 2 : 256;
    while (m->n * 2 >= nc) nc *= 2;
    uint64_t *k = calloc(nc, sizeof(*k)), *v = calloc(nc, sizeof(*v));
    if (!k || !v) {
        free(k), free(v);
        return 0;
    }
    for (size_t i = 0; i < m->cap; i++)
        if (m->k[i] != UM_EMPTY && m->k[i] != UM_TOMB) {
            size_t s = um_slot(m->k[i], nc);
            while (k[s] != UM_EMPTY) s = (s + 1) & (nc - 1);
            k[s] = m->k[i], v[s] = m->v[i];
        }
    free(m->k), free(m->v);
    m->k = k, m->v = v, m->cap = nc, m->used = m->n;
    return 1;
}

static uint64_t *um_find(const umap *m, uint64_t k)
{
    if (!m->cap || k == UM_EMPTY || k == UM_TOMB) return NULL;
    for (size_t s = um_slot(k, m->cap), i = 0; i < m->cap; i++, s = (s + 1) & (m->cap - 1)) {
        if (m->k[s] == UM_EMPTY) return NULL;
        if (m->k[s] == k) return &m->v[s];
    }
    return NULL;
}

static uint64_t um_get(const umap *m, uint64_t k)
{
    uint64_t *v = um_find(m, k);
    return v ? *v : 0;
}

static int um_put(umap *m, uint64_t k, uint64_t v)
{
    if (k == UM_EMPTY || k == UM_TOMB) return 0;
    uint64_t *f = um_find(m, k);
    if (f) {
        *f = v;
        return 1;
    }
    if ((m->used + 1) * 4 >= m->cap * 3 && !um_grow(m)) return 0;
    size_t s = um_slot(k, m->cap);
    while (m->k[s] != UM_EMPTY && m->k[s] != UM_TOMB) s = (s + 1) & (m->cap - 1);
    if (m->k[s] == UM_EMPTY) m->used++;
    m->k[s] = k, m->v[s] = v, m->n++;
    return 1;
}

static void um_del(umap *m, uint64_t k)
{
    uint64_t *v = um_find(m, k);
    if (!v) return;
    m->k[v - m->v] = UM_TOMB;
    m->n--;
}

static void um_free(umap *m)
{
    free(m->k), free(m->v);
    memset(m, 0, sizeof(*m));
}

/* ------------------------------------------------------------------ the recorder */
struct vkb_rcp {
    FILE *f;
    char *vbuf;   /* the FILE's buffer: records are written when it fills, at vkb_rcp_flush and at the close (no write per record) */
    umap ids;     /* record ids in the file -> kind (| RCP_LOADED: it was in the file at the open) */
    umap handles; /* live handle -> its content id */
    uint64_t max; /* the file's limit in bytes (0: none) */
    vkb_rcp_stats st;
};
#define RCP_LOADED 0x100u
#define RCP_INLINE_MARK 0x43504352u /* "RCPC": a stage's inline code stand-in (vkb_rcp_gfx) */
#define RCP_CHAIN_MAX 4
#define RCP_STRUCT_MAX 128
#define RCP_VBUF (64u << 10)

static size_t pad8(size_t n) { return (n + 7) & ~(size_t)7; }

/* walks a file's records; returns the offset after the last whole one */
static size_t scan(const uint8_t *buf, size_t len, umap *ids, uint64_t *records)
{
    size_t off = RCP_HDR;
    while (off + RCP_RHDR <= len) {
        uint32_t kind, n;
        uint64_t id, chk;
        memcpy(&kind, buf + off, 4), memcpy(&n, buf + off + 4, 4), memcpy(&id, buf + off + 8, 8), memcpy(&chk, buf + off + 16, 8);
        if (!kind || kind >= VKB_RCP_KINDS || n > RCP_MAX_REC || off + RCP_RHDR + pad8(n) > len) break;
        if (hmix(H_OFF, buf + off + RCP_RHDR, n) != chk) break;
        if (ids) um_put(ids, id, kind | RCP_LOADED);
        if (records) records[kind]++;
        off += RCP_RHDR + pad8(n);
    }
    return off;
}

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *buf = NULL;
    struct stat sb;
    if (fstat(fileno(f), &sb) == 0 && sb.st_size >= 0 && (buf = malloc((size_t)sb.st_size + 1))) {
        *len = fread(buf, 1, (size_t)sb.st_size, f);
    }
    fclose(f);
    return buf;
}

static int header_fp(const uint8_t *buf, size_t len, uint64_t *fp)
{
    if (len < RCP_HDR || memcmp(buf, RCP_MAGIC, 8)) return 0;
    memcpy(fp, buf + 8, 8);
    return 1;
}

static vkb_rcp *rcp_open(const char *path, uint64_t fp, int ro, char *why, size_t cap);
vkb_rcp *vkb_rcp_open(const char *path, uint64_t fp, char *why, size_t cap) { return rcp_open(path, fp, 0, why, cap); }
vkb_rcp *vkb_rcp_open_ro(const char *path, uint64_t fp, char *why, size_t cap) { return rcp_open(path, fp, 1, why, cap); }

static vkb_rcp *rcp_open(const char *path, uint64_t fp, int ro, char *why, size_t cap)
{
    vkb_rcp *r = calloc(1, sizeof(*r));
    if (!r) {
        snprintf(why, cap, "no memory");
        return NULL;
    }
    size_t len = 0, keep = 0;
    uint8_t *buf = slurp(path, &len);
    uint64_t ffp = 0;
    if (buf && header_fp(buf, len, &ffp) && ffp == fp) {
        keep = scan(buf, len, &r->ids, r->st.records);
        r->st.dropped_bytes = len - keep;
    } else if (buf && len && !ro) {
        char old[1024];
        snprintf(old, sizeof(old), "%s.old", path);
        if (rename(path, old) != 0) unlink(path);
    }
    free(buf);
    if (ro) { /* nothing is written through this one */
        r->st.bytes = keep ? keep : RCP_HDR;
        return r;
    }
    if (keep) {
        if (r->st.dropped_bytes && truncate(path, (off_t)keep) != 0) {
            snprintf(why, cap, "cut %s: %s", path, strerror(errno));
            vkb_rcp_close(r);
            return NULL;
        }
        r->f = fopen(path, "ab");
    } else {
        r->f = fopen(path, "wb");
        if (r->f && (fwrite(RCP_MAGIC, 1, 8, r->f) != 8 || fwrite(&fp, 8, 1, r->f) != 1)) {
            fclose(r->f);
            r->f = NULL;
        }
    }
    if (!r->f) {
        snprintf(why, cap, "open %s: %s", path, strerror(errno));
        vkb_rcp_close(r);
        return NULL;
    }
    r->st.bytes = keep ? keep : RCP_HDR;
    if ((r->vbuf = malloc(RCP_VBUF))) setvbuf(r->f, r->vbuf, _IOFBF, RCP_VBUF);
    return r;
}

void vkb_rcp_set_max(vkb_rcp *r, uint64_t bytes) { r->max = bytes; }
int vkb_rcp_loaded(const vkb_rcp *r, uint64_t id) { return (um_get(&r->ids, id) & RCP_LOADED) != 0; }
int vkb_rcp_has(const vkb_rcp *r, uint64_t id) { return um_get(&r->ids, id) != 0; }
size_t vkb_rcp_count(const vkb_rcp *r, int kind, int (*pred)(void *u, uint64_t id), void *u)
{
    size_t n = 0;
    for (size_t i = 0; i < r->ids.cap; i++) {
        uint64_t k = r->ids.k[i];
        if (k != UM_EMPTY && k != UM_TOMB && (int)(r->ids.v[i] & 0xFF) == kind && (!pred || pred(u, k))) n++;
    }
    return n;
}
void vkb_rcp_flush(vkb_rcp *r)
{
    if (r && r->f) fflush(r->f);
}

void vkb_rcp_close(vkb_rcp *r)
{
    if (!r) return;
    if (r->f) fclose(r->f);
    free(r->vbuf);
    um_free(&r->ids);
    um_free(&r->handles);
    free(r);
}

void vkb_rcp_get_stats(const vkb_rcp *r, vkb_rcp_stats *s) { *s = r->st; }

/* one record (once per id) */
static int put(vkb_rcp *r, int kind, uint64_t id, const void *payload, size_t n)
{
    if (um_get(&r->ids, id)) return 0;
    if (!r->f) return -1; /* read only (vkb_rcp_open_ro) */
    if (r->max && r->st.bytes + RCP_RHDR + pad8(n) > r->max) { /* at its limit: nothing more is written (said by the caller) */
        r->st.full = 1;
        return -1;
    }
    static const uint8_t zero[8];
    uint32_t k = (uint32_t)kind, len = (uint32_t)n;
    uint64_t chk = hmix(H_OFF, payload, n);
    int ok = fwrite(&k, 4, 1, r->f) == 1 && fwrite(&len, 4, 1, r->f) == 1 && fwrite(&id, 8, 1, r->f) == 1 &&
             fwrite(&chk, 8, 1, r->f) == 1 && (!n || fwrite(payload, 1, n, r->f) == n) &&
             (pad8(n) == n || fwrite(zero, 1, pad8(n) - n, r->f) == pad8(n) - n);
    if (!ok) return -1;
    um_put(&r->ids, id, (uint64_t)kind);
    r->st.records[kind]++;
    r->st.written++;
    r->st.bytes += RCP_RHDR + pad8(n);
    return 1;
}

static int put_enc(vkb_rcp *r, int kind, uint64_t id, vkb_enc *e)
{
    int ok = !e->oom && e->buf ? put(r, kind, id, e->buf, e->len) : -1;
    vkb_enc_free(e);
    return ok;
}

static uint64_t hid(const vkb_rcp *r, uint64_t h) { return h ? um_get(&r->handles, h) : 0; }

uint64_t vkb_rcp_module(vkb_rcp *r, uint64_t h, const uint32_t *code, size_t size)
{
    if (!code || !size) return 0;
    uint64_t id = code_id(code, size);
    if (put(r, VKB_RCP_CODE, id, code, size) < 0) return 0;
    um_put(&r->handles, h, id);
    return id;
}

uint64_t vkb_rcp_sampler(vkb_rcp *r, uint64_t h, const VkSamplerCreateInfo *ci)
{
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO) return 0;
    uint64_t id = hchain(HSPAN(hval(H_OFF, 0x73616d70u), ci, flags, unnormalizedCoordinates), ci->pNext) | 1;
    vkb_enc e;
    vkb_enc_init(&e);
    vkb_enc_VkSamplerCreateInfo(&e, ci);
    if (put_enc(r, VKB_RCP_SAMPLER, id, &e) < 0) return 0;
    um_put(&r->handles, h, id);
    return id;
}

uint64_t vkb_rcp_set_layout(vkb_rcp *r, uint64_t h, const VkDescriptorSetLayoutCreateInfo *ci)
{
    uint32_t nb = ci->pBindings ? ci->bindingCount : 0, nimm = 0;
    for (uint32_t i = 0; i < nb; i++)
        if (ci->pBindings[i].pImmutableSamplers) nimm += ci->pBindings[i].descriptorCount;
    VkDescriptorSetLayoutBinding *b = calloc(nb ? nb : 1, sizeof(*b));
    VkSampler *imm = calloc(nimm ? nimm : 1, sizeof(*imm));
    uint64_t id = 0;
    if (!b || !imm) goto out;
    uint64_t hh = hval(hval(H_OFF, 0x73657466u), ci->flags);
    hh = hval(hh, nb);
    for (uint32_t i = 0, k = 0; i < nb; i++) {
        b[i] = ci->pBindings[i];
        hh = HSPAN(hh, &b[i], binding, stageFlags);
        if (b[i].pImmutableSamplers) {
            for (uint32_t j = 0; j < b[i].descriptorCount; j++) {
                uint64_t sid = hid(r, (uint64_t)(uintptr_t)b[i].pImmutableSamplers[j]);
                if (!sid) goto out; /* a sampler not recorded (unseen, YCbCr) */
                imm[k + j] = (VkSampler)(uintptr_t)sid;
                hh = hval(hh, sid);
            }
            b[i].pImmutableSamplers = &imm[k];
            k += b[i].descriptorCount;
        } else hh = hval(hh, 0);
    }
    hh = hchain(hh, ci->pNext) | 1;
    VkDescriptorSetLayoutCreateInfo c = *ci;
    c.pBindings = nb ? b : NULL;
    vkb_enc e;
    vkb_enc_init(&e);
    vkb_enc_VkDescriptorSetLayoutCreateInfo(&e, &c);
    if (put_enc(r, VKB_RCP_SETL, hh, &e) < 0) goto out;
    um_put(&r->handles, h, hh);
    id = hh;
out:
    free(b), free(imm);
    return id;
}

uint64_t vkb_rcp_pipe_layout(vkb_rcp *r, uint64_t h, const VkPipelineLayoutCreateInfo *ci)
{
    uint32_t ns = ci->pSetLayouts ? ci->setLayoutCount : 0;
    VkDescriptorSetLayout *sl = calloc(ns ? ns : 1, sizeof(*sl));
    if (!sl) return 0;
    uint64_t hh = hval(hval(H_OFF, 0x706c6179u), ci->flags);
    hh = hval(hh, ci->setLayoutCount);
    for (uint32_t i = 0; i < ns; i++) {
        uint64_t raw = (uint64_t)(uintptr_t)ci->pSetLayouts[i], sid = raw ? hid(r, raw) : 0;
        if (raw && !sid) {
            free(sl);
            return 0;
        }
        sl[i] = (VkDescriptorSetLayout)(uintptr_t)sid;
        hh = hval(hh, sid);
    }
    hh = hval(hh, ci->pushConstantRangeCount);
    hh = HARR(hh, ci->pPushConstantRanges, ci->pushConstantRangeCount);
    hh = hchain(hh, ci->pNext) | 1;
    VkPipelineLayoutCreateInfo c = *ci;
    c.pSetLayouts = ns ? sl : NULL;
    vkb_enc e;
    vkb_enc_init(&e);
    vkb_enc_VkPipelineLayoutCreateInfo(&e, &c);
    int ok = put_enc(r, VKB_RCP_PIPEL, hh, &e);
    free(sl);
    if (ok < 0) return 0;
    um_put(&r->handles, h, hh);
    return hh;
}

uint64_t vkb_rcp_render_pass(vkb_rcp *r, uint64_t h, const VkRenderPassCreateInfo *ci)
{
    uint64_t hh = hval(hval(H_OFF, 0x72707373u), ci->flags);
    hh = hval(hh, ci->attachmentCount);
    hh = HARR(hh, ci->pAttachments, ci->attachmentCount);
    hh = hval(hh, ci->subpassCount);
    for (uint32_t i = 0; ci->pSubpasses && i < ci->subpassCount; i++) {
        const VkSubpassDescription *s = &ci->pSubpasses[i];
        hh = hval(hh, (uint64_t)s->flags << 32 | s->pipelineBindPoint);
        hh = HARR(hval(hh, s->inputAttachmentCount), s->pInputAttachments, s->inputAttachmentCount);
        hh = HARR(hval(hh, s->colorAttachmentCount), s->pColorAttachments, s->colorAttachmentCount);
        hh = HARR(hh, s->pResolveAttachments, s->pResolveAttachments ? s->colorAttachmentCount : 0);
        hh = HARR(hh, s->pDepthStencilAttachment, s->pDepthStencilAttachment ? 1 : 0);
        hh = HARR(hval(hh, s->preserveAttachmentCount), s->pPreserveAttachments, s->preserveAttachmentCount);
    }
    hh = hval(hh, ci->dependencyCount);
    hh = HARR(hh, ci->pDependencies, ci->dependencyCount);
    hh = hchain(hh, ci->pNext) | 1;
    vkb_enc e;
    vkb_enc_init(&e);
    vkb_enc_VkRenderPassCreateInfo(&e, ci);
    if (put_enc(r, VKB_RCP_RP, hh, &e) < 0) return 0;
    um_put(&r->handles, h, hh);
    return hh;
}

void vkb_rcp_forget(vkb_rcp *r, uint64_t h) { um_del(&r->handles, h); }

int vkb_rcp_gfx(vkb_rcp *r, const VkGraphicsPipelineCreateInfo *ci, uint64_t *idp)
{
    if (ci->stageCount > 8 || (ci->stageCount && !ci->pStages)) goto refused;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR && ((const VkPipelineLibraryCreateInfoKHR *)b)->libraryCount) goto refused;
    VkPipelineShaderStageCreateInfo st[8];
    uint64_t mids[8] = {0};
    for (uint32_t i = 0; i < ci->stageCount; i++) {
        st[i] = ci->pStages[i];
        if (st[i].module) {
            if (!(mids[i] = hid(r, (uint64_t)(uintptr_t)st[i].module))) goto refused;
            st[i].module = (VkShaderModule)(uintptr_t)mids[i];
        } /* else the code rides in the stage's pNext (hashed by hchain, kept in the payload) */
    }
    uint64_t lid = hid(r, (uint64_t)(uintptr_t)ci->layout), rid = ci->renderPass ? hid(r, (uint64_t)(uintptr_t)ci->renderPass) : 0;
    if ((ci->layout && !lid) || (ci->renderPass && !rid)) goto refused;
    uint64_t id = vkb_rcp_gfx_id_raw(ci, mids, lid, rid);
    if (idp) *idp = id;
    if (um_get(&r->ids, id)) {
        r->st.gfx_known++;
        return 0;
    }
    /* Code inline in a stage (VkShaderModuleCreateInfo in its pNext: DXVK with maintenance5) goes in a CODE record of its own,
     * once per content, and the stage keeps a 16-byte stand-in that names it (the replay puts the code back, inline as the
     * game had it): otherwise every pipeline would carry its shaders' whole code. */
    uint8_t chain[8][RCP_CHAIN_MAX][RCP_STRUCT_MAX];
    uint32_t mark[8][4];
    for (uint32_t i = 0; i < ci->stageCount; i++) {
        if (st[i].module || !st[i].pNext) continue;
        const void **link = &st[i].pNext;
        int k = 0;
        for (const VkBaseInStructure *b = ci->pStages[i].pNext; b; b = b->pNext) {
            size_t sz = vkb_struct_size(b->sType);
            if (k == RCP_CHAIN_MAX || !sz || sz > RCP_STRUCT_MAX) goto refused;
            memcpy(chain[i][k], b, sz);
            VkBaseOutStructure *cp = (VkBaseOutStructure *)chain[i][k];
            if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                VkShaderModuleCreateInfo *m = (VkShaderModuleCreateInfo *)cp;
                if (m->pCode && m->codeSize) {
                    uint64_t cid = code_id(m->pCode, m->codeSize);
                    if (put(r, VKB_RCP_CODE, cid, m->pCode, m->codeSize) < 0) goto refused;
                    mark[i][0] = RCP_INLINE_MARK, mark[i][1] = (uint32_t)cid, mark[i][2] = (uint32_t)(cid >> 32), mark[i][3] = 0;
                    m->pCode = mark[i], m->codeSize = sizeof(mark[i]);
                }
            }
            cp->pNext = NULL;
            *link = cp;
            link = (const void **)&cp->pNext;
            k++;
        }
    }
    VkGraphicsPipelineCreateInfo c = *ci;
    if (c.stageCount) c.pStages = st;
    c.layout = (VkPipelineLayout)(uintptr_t)lid;
    c.renderPass = (VkRenderPass)(uintptr_t)rid;
    c.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
    c.basePipelineHandle = VK_NULL_HANDLE, c.basePipelineIndex = -1;
    vkb_enc e;
    vkb_enc_init(&e);
    vkb_enc_VkGraphicsPipelineCreateInfo(&e, &c);
    if (put_enc(r, VKB_RCP_GFX, id, &e) < 0) goto refused;
    r->st.gfx_new++;
    return 1;
refused:
    r->st.gfx_refused++;
    return -1;
}

/* ------------------------------------------------------------------ the replay's rebuild
 * The file is indexed first (id -> record); then its graphics records are taken in file order (the order the game first needed
 * them) and each one's objects are made only when it is wanted (ops->want): a recipe whose pipelines the cache already holds
 * makes nothing. Objects stay made while later records name them (most do: records of one scene come together), all of them
 * dropped when more than ops->keep_max are alive and at the end. */
typedef struct made_obj {
    int kind;
    uint64_t h;
} made_obj;

typedef struct rp_ctx {
    const uint8_t *buf;
    umap idx;  /* id -> record offset + 1 */
    umap made; /* id -> handle */
    made_obj *objs;
    size_t nobj, capobj;
    vkb_arena ar; /* objects' decodes (kept until the graphics record that needed them is done) */
    const vkb_rcp_replay_ops *ops;
    void *u;
} rp_ctx;

static void rp_drop_all(rp_ctx *c)
{
    for (size_t i = c->nobj; c->ops->drop && i-- > 0;) c->ops->drop(c->u, c->objs[i].kind, c->objs[i].h); /* namers before what they name */
    c->nobj = 0;
    um_free(&c->made);
}

static uint64_t rp_obtain(rp_ctx *c, uint64_t id, int depth)
{
    if (!id) return 0;
    uint64_t h = um_get(&c->made, id);
    if (h) return h;
    uint64_t off1 = um_get(&c->idx, id);
    if (!off1 || depth > 4) return 0;
    size_t off = (size_t)(off1 - 1);
    uint32_t kind, n;
    memcpy(&kind, c->buf + off, 4), memcpy(&n, c->buf + off + 4, 4);
    const uint8_t *pl = c->buf + off + RCP_RHDR;
    vkb_dec d;
    vkb_dec_init(&d, pl, n, &c->ar, NULL, 0);
    int missing = 0;
#define OBTAIN(T, x)                                                                                                                       \
    do {                                                                                                                                   \
        if (x) {                                                                                                                           \
            uint64_t m_ = rp_obtain(c, (uint64_t)(uintptr_t)(x), depth + 1);                                                               \
            if (!m_) missing = 1;                                                                                                          \
            (x) = (T)(uintptr_t)m_;                                                                                                        \
        }                                                                                                                                  \
    } while (0)
    if (kind == VKB_RCP_CODE) {
        h = c->ops->make(c->u, (int)kind, id, NULL, (const uint32_t *)pl, n);
    } else if (kind == VKB_RCP_SAMPLER) {
        VkSamplerCreateInfo ci;
        vkb_dec_VkSamplerCreateInfo(&d, &ci);
        if (!d.err) h = c->ops->make(c->u, (int)kind, id, &ci, NULL, 0);
    } else if (kind == VKB_RCP_SETL) {
        VkDescriptorSetLayoutCreateInfo ci;
        vkb_dec_VkDescriptorSetLayoutCreateInfo(&d, &ci);
        if (d.err) return 0;
        VkDescriptorSetLayoutBinding *b = ci.bindingCount ? vkb_arena_alloc(&c->ar, ci.bindingCount * sizeof(*b)) : NULL;
        if (ci.bindingCount && !b) return 0;
        for (uint32_t i = 0; b && i < ci.bindingCount; i++) {
            b[i] = ci.pBindings[i];
            if (b[i].pImmutableSamplers) {
                VkSampler *s = vkb_arena_alloc(&c->ar, b[i].descriptorCount * sizeof(*s));
                if (!s) return 0;
                for (uint32_t j = 0; j < b[i].descriptorCount; j++) {
                    s[j] = b[i].pImmutableSamplers[j];
                    OBTAIN(VkSampler, s[j]);
                }
                b[i].pImmutableSamplers = s;
            }
        }
        ci.pBindings = b;
        if (!missing) h = c->ops->make(c->u, (int)kind, id, &ci, NULL, 0);
    } else if (kind == VKB_RCP_PIPEL) {
        VkPipelineLayoutCreateInfo ci;
        vkb_dec_VkPipelineLayoutCreateInfo(&d, &ci);
        if (d.err) return 0;
        VkDescriptorSetLayout *sl = ci.setLayoutCount ? vkb_arena_alloc(&c->ar, ci.setLayoutCount * sizeof(*sl)) : NULL;
        if (ci.setLayoutCount && !sl) return 0;
        for (uint32_t i = 0; sl && i < ci.setLayoutCount; i++) {
            sl[i] = ci.pSetLayouts[i];
            OBTAIN(VkDescriptorSetLayout, sl[i]);
        }
        ci.pSetLayouts = sl;
        if (!missing) h = c->ops->make(c->u, (int)kind, id, &ci, NULL, 0);
    } else if (kind == VKB_RCP_RP) {
        VkRenderPassCreateInfo ci;
        vkb_dec_VkRenderPassCreateInfo(&d, &ci);
        if (!d.err) h = c->ops->make(c->u, (int)kind, id, &ci, NULL, 0);
    }
#undef OBTAIN
    if (!h || h == VKB_RCP_STOP) return 0;
    um_put(&c->made, id, h);
    if (c->nobj == c->capobj) {
        size_t nc = c->capobj ? c->capobj * 2 : 64;
        made_obj *no = realloc(c->objs, nc * sizeof(*no));
        if (no) c->objs = no, c->capobj = nc;
    }
    if (c->nobj < c->capobj) c->objs[c->nobj].kind = (int)kind, c->objs[c->nobj++].h = h;
    return h;
}

long vkb_rcp_replay2(const char *path, uint64_t fp, const vkb_rcp_replay_ops *ops, void *u, vkb_rcp_replay_stats *st)
{
    vkb_rcp_replay_stats z;
    if (!st) st = &z;
    memset(st, 0, sizeof(*st));
    size_t len = 0;
    uint8_t *buf = slurp(path, &len);
    uint64_t ffp = 0;
    if (!buf || !header_fp(buf, len, &ffp) || ffp != fp) {
        free(buf);
        return -1;
    }
    rp_ctx c;
    memset(&c, 0, sizeof(c));
    c.buf = buf, c.ops = ops, c.u = u;
    size_t end = scan(buf, len, NULL, NULL);
    for (size_t off = RCP_HDR; off < end;) {
        uint32_t kind, n;
        uint64_t id;
        memcpy(&kind, buf + off, 4), memcpy(&n, buf + off + 4, 4), memcpy(&id, buf + off + 8, 8);
        if (kind == VKB_RCP_GFX) st->gfx++;
        else um_put(&c.idx, id, (uint64_t)off + 1);
        off += RCP_RHDR + pad8(n);
    }
    vkb_arena gar; /* the graphics record's decode */
    memset(&gar, 0, sizeof(gar));
    long made = 0;
    for (size_t off = RCP_HDR; off < end && !st->stopped;) {
        uint32_t kind, n;
        uint64_t id;
        memcpy(&kind, buf + off, 4), memcpy(&n, buf + off + 4, 4), memcpy(&id, buf + off + 8, 8);
        const uint8_t *pl = buf + off + RCP_RHDR;
        off += RCP_RHDR + pad8(n);
        if (kind != VKB_RCP_GFX) continue;
        if (ops->want) {
            int w = ops->want(u, id);
            if (w < 0) {
                st->stopped = 1;
                break;
            }
            if (!w) {
                st->unwanted++;
                continue;
            }
        }
        vkb_arena_reset(&gar);
        vkb_dec d;
        vkb_dec_init(&d, pl, n, &gar, NULL, 0);
        VkGraphicsPipelineCreateInfo ci;
        vkb_dec_VkGraphicsPipelineCreateInfo(&d, &ci);
        if (d.err || ci.stageCount > 8) {
            st->missing++;
            continue;
        }
        int missing = 0;
        VkPipelineShaderStageCreateInfo *stg = ci.stageCount ? vkb_arena_alloc(&gar, ci.stageCount * sizeof(*stg)) : NULL;
        if (ci.stageCount && !stg) missing = 1;
        for (uint32_t i = 0; stg && i < ci.stageCount; i++) {
            stg[i] = ci.pStages[i];
            if (stg[i].module) {
                uint64_t m = rp_obtain(&c, (uint64_t)(uintptr_t)stg[i].module, 0);
                if (!m) missing = 1;
                stg[i].module = (VkShaderModule)(uintptr_t)m;
            }
        }
        for (uint32_t i = 0; stg && !missing && i < ci.stageCount; i++) /* inline code stand-ins: the code back from its record */
            for (const VkBaseInStructure *b = stg[i].pNext; b; b = b->pNext) {
                if (b->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) continue;
                VkShaderModuleCreateInfo *m = (VkShaderModuleCreateInfo *)b;
                if (m->codeSize != 16 || !m->pCode || m->pCode[0] != RCP_INLINE_MARK) continue;
                uint64_t cid = (uint64_t)m->pCode[1] | (uint64_t)m->pCode[2] << 32, off1 = um_get(&c.idx, cid);
                if (!off1) {
                    missing = 1;
                    break;
                }
                uint32_t cn;
                memcpy(&cn, buf + off1 - 1 + 4, 4);
                m->pCode = (const uint32_t *)(buf + off1 - 1 + RCP_RHDR), m->codeSize = cn;
            }
        ci.pStages = stg;
        if (ci.layout) {
            uint64_t m = rp_obtain(&c, (uint64_t)(uintptr_t)ci.layout, 0);
            if (!m) missing = 1;
            ci.layout = (VkPipelineLayout)(uintptr_t)m;
        }
        if (ci.renderPass) {
            uint64_t m = rp_obtain(&c, (uint64_t)(uintptr_t)ci.renderPass, 0);
            if (!m) missing = 1;
            ci.renderPass = (VkRenderPass)(uintptr_t)m;
        }
        if (missing) {
            st->missing++;
        } else {
            uint64_t r = ops->make(u, VKB_RCP_GFX, id, &ci, NULL, 0);
            if (r == VKB_RCP_STOP) st->stopped = 1;
            else if (r) made++;
            else st->failed++;
        }
        vkb_arena_reset(&c.ar);
        if (ops->keep_max && c.nobj > ops->keep_max) {
            rp_drop_all(&c);
            st->drops++;
        }
    }
    st->objects_peak = c.capobj; /* (an upper bound) */
    rp_drop_all(&c);
    vkb_arena_free(&gar);
    vkb_arena_free(&c.ar);
    free(c.objs);
    um_free(&c.idx);
    free(buf);
    st->made = (uint64_t)made;
    return made;
}

long vkb_rcp_replay(const char *path, uint64_t fp, vkb_rcp_make_fn make, vkb_rcp_drop_fn drop, void *u, uint64_t *skipped)
{
    vkb_rcp_replay_ops ops = {make, drop, NULL, 0};
    vkb_rcp_replay_stats st;
    long r = vkb_rcp_replay2(path, fp, &ops, u, &st);
    if (skipped) *skipped = r < 0 ? 0 : st.missing + st.failed;
    return r;
}
