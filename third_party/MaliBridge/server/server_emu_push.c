/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * VK_KHR_push_descriptor on a driver without it (Mali-G720 r44p1). vkd3d-proton refuses to start
 * without it ("Push descriptors are not supported by this implementation"), so no D3D12 game ran.
 *
 * A pushed set becomes an ordinary one: allocated from the command buffer's scratch pools
 * (server_emu_cmdstate.c, reset when the command buffer is begun again), written, and bound in its
 * place. The layouts made for pushing lose the push flag; templates made for pushing become set
 * templates of the same entries on the layout the pipeline layout names for that set. Writes and
 * template updates go through the whole dispatch table (null descriptors, set names), binds through
 * the command-state tracker the other emulations restore from. Exact, at the cost of a descriptor
 * set per push.
 *
 * A push updates only the bindings it names; the others keep what was pushed before (Vulkan). Each new
 * set therefore starts as a copy of the bindings the command buffer pushed earlier into the same set of
 * the same bind point with the same set layout (vkUpdateDescriptorSets copies, then the push's own
 * writes). Before (SPILL 11-25) a set held only that push's writes: after a partial push - vkd3d-proton
 * pushes only its dirty root descriptors - the other bindings were undefined. A different set layout at
 * that set starts empty (it is incompatible: Vulkan leaves the old pushes undefined there too); begin
 * forgets everything (server_emu_cmdstate.c).
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"

#include <stdlib.h>
#include <string.h>

#define MAP_BUCKETS 512

typedef struct layout_rec {
    VkPipelineLayout layout;
    uint32_t nsets;
    VkDescriptorSetLayout *sets;
    struct layout_rec *next;
} layout_rec;

typedef struct tmpl_rec {
    VkDescriptorUpdateTemplate tmpl;
    VkPipelineBindPoint bind_point;
    uint64_t bindings; /* the bindings its entries write (bit = binding number; bit 63 = a number >= 63) */
    struct tmpl_rec *next;
} tmpl_rec;

/* A set layout made for pushing: its bindings, for the copies that carry earlier pushes over. */
typedef struct dsl_rec {
    VkDescriptorSetLayout dsl;
    uint32_t n;
    struct {
        uint32_t binding, count;
    } *b;
    struct dsl_rec *next;
} dsl_rec;

/* Per command buffer: the set the last push made at each (bind point, set), and the bindings pushed into
 * it so far (bit = binding number; bit 63 = a number >= 63, then every binding is carried over). */
#define PUSH_SLOTS 16
typedef struct push_cb {
    struct {
        uint32_t bp, set;
        VkDescriptorSetLayout dsl;
        VkDescriptorSet ds;
        uint64_t pushed;
    } e[PUSH_SLOTS];
    uint32_t n, next_victim;
} push_cb;

static uint64_t binding_bit(uint32_t binding) { return binding < 63 ? 1ull << binding : 1ull << 63; }

typedef struct push_state {
    pthread_mutex_t lock;
    layout_rec *layouts[MAP_BUCKETS];
    tmpl_rec *tmpls[MAP_BUCKETS];
    dsl_rec *dsls[MAP_BUCKETS];
    PFN_vkCreateDescriptorSetLayout create_dsl;
    PFN_vkCreatePipelineLayout create_pl;
    PFN_vkDestroyPipelineLayout destroy_pl;
    PFN_vkCreateDescriptorUpdateTemplate create_tmpl;
    PFN_vkDestroyDescriptorUpdateTemplate destroy_tmpl;
    PFN_vkCmdBindDescriptorSets bind; /* the command-state tracker's */
} push_state;

static push_state *states[4096];

static push_state *st(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t && t->id < 4096 ? states[t->id] : NULL;
}

static unsigned hb(uint64_t k)
{
    k ^= k >> 31;
    k *= 0x94d049bb133111ebull;
    return (unsigned)(k >> 55) & (MAP_BUCKETS - 1);
}

static VkDescriptorSetLayout set_layout(push_state *s, VkPipelineLayout layout, uint32_t set)
{
    VkDescriptorSetLayout r = VK_NULL_HANDLE;
    pthread_mutex_lock(&s->lock);
    for (layout_rec *l = s->layouts[hb((uint64_t)(uintptr_t)layout)]; l; l = l->next)
        if (l->layout == layout) {
            if (set < l->nsets) r = l->sets[set];
            break;
        }
    pthread_mutex_unlock(&s->lock);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL p_CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *ci,
                                                                  const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
    push_state *s = st();
    int push = !!(ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT);
    ((VkDescriptorSetLayoutCreateInfo *)ci)->flags &= ~(VkDescriptorSetLayoutCreateFlags)VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
    VkResult r = s->create_dsl(device, ci, a, out);
    if (r != VK_SUCCESS || !push) return r;
    /* Keyed by handle; a handle the driver hands out again after a destroy replaces the old record. */
    dsl_rec *d = calloc(1, sizeof(*d));
    if (!d) return r;
    d->dsl = *out;
    d->b = calloc(ci->bindingCount ? ci->bindingCount : 1, sizeof(*d->b));
    if (!d->b) {
        free(d);
        return r;
    }
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
        /* samplers fixed by the layout need no copy (and may not be written) */
        if (!b->descriptorCount || (b->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER && b->pImmutableSamplers)) continue;
        d->b[d->n].binding = b->binding;
        d->b[d->n].count = b->descriptorCount;
        d->n++;
    }
    pthread_mutex_lock(&s->lock);
    unsigned h = hb((uint64_t)(uintptr_t)*out);
    for (dsl_rec **pp = &s->dsls[h]; *pp; pp = &(*pp)->next)
        if ((*pp)->dsl == *out) {
            dsl_rec *old = *pp;
            *pp = old->next;
            free(old->b);
            free(old);
            break;
        }
    d->next = s->dsls[h];
    s->dsls[h] = d;
    pthread_mutex_unlock(&s->lock);
    return r;
}

/* Copies into ds the bindings cb pushed earlier into (bp, set) with the same set layout, then records ds as that
 * slot's set with `written` added. Called after ds is allocated and before the push's own writes go in. */
static void carry_over(push_state *s, VkCommandBuffer cb, uint32_t bp, uint32_t set, VkDescriptorSetLayout dsl,
                       VkDescriptorSet ds, uint64_t written)
{
    push_cb *p = vkb_emu_cb_push(vkb_emu_cur(), cb, sizeof(push_cb));
    if (!p) return;
    uint32_t k = 0;
    while (k < p->n && (p->e[k].bp != bp || p->e[k].set != set)) k++;
    if (k == p->n) {
        if (p->n < PUSH_SLOTS) p->n++;
        else k = p->next_victim++ % PUSH_SLOTS; /* more than 16 pushed sets live in one command buffer: forget one */
        p->e[k].bp = bp, p->e[k].set = set, p->e[k].dsl = VK_NULL_HANDLE, p->e[k].pushed = 0;
    }
    /* every binding pushed before, written ones included: the push may write only some elements of an array
     * binding, and its writes land after the copies */
    uint64_t carry = p->e[k].dsl == dsl ? p->e[k].pushed : 0;
    if (carry && p->e[k].ds) {
        VkCopyDescriptorSet local[16], *cp = local;
        uint32_t nc = 0, cap = 16;
        pthread_mutex_lock(&s->lock);
        dsl_rec *d = s->dsls[hb((uint64_t)(uintptr_t)dsl)];
        while (d && d->dsl != dsl) d = d->next;
        for (uint32_t i = 0; d && i < d->n; i++) {
            if (!(carry & binding_bit(d->b[i].binding))) continue; /* numbers >= 63 share bit 63 */
            if (nc == cap) {
                VkCopyDescriptorSet *ncp = malloc(2 * cap * sizeof(*ncp));
                if (!ncp) break;
                memcpy(ncp, cp, nc * sizeof(*ncp));
                if (cp != local) free(cp);
                cp = ncp, cap *= 2;
            }
            cp[nc++] = (VkCopyDescriptorSet){VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, p->e[k].ds, d->b[i].binding, 0,
                                             ds, d->b[i].binding, 0, d->b[i].count};
        }
        pthread_mutex_unlock(&s->lock);
        if (nc) {
            vkb_srv_table *t = vkb_srv_current_table();
            t->dt.vkUpdateDescriptorSets(t->device, 0, NULL, nc, cp);
        }
        if (cp != local) free(cp);
    }
    if (p->e[k].dsl != dsl) p->e[k].pushed = 0;
    p->e[k].dsl = dsl;
    p->e[k].ds = ds;
    p->e[k].pushed |= written;
}

static VKAPI_ATTR VkResult VKAPI_CALL p_CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *ci,
                                                             const VkAllocationCallbacks *a, VkPipelineLayout *out)
{
    push_state *s = st();
    vkb_srv_note_pipeline_layout(ci);
    VkResult r = s->create_pl(device, ci, a, out);
    if (r != VK_SUCCESS) return r;
    layout_rec *l = calloc(1, sizeof(*l));
    if (!l) return r;
    l->layout = *out;
    l->nsets = ci->setLayoutCount;
    l->sets = malloc((ci->setLayoutCount ? ci->setLayoutCount : 1) * sizeof(*l->sets));
    if (!l->sets) {
        free(l);
        return r;
    }
    if (ci->setLayoutCount) memcpy(l->sets, ci->pSetLayouts, ci->setLayoutCount * sizeof(*l->sets));
    pthread_mutex_lock(&s->lock);
    unsigned b = hb((uint64_t)(uintptr_t)*out);
    l->next = s->layouts[b];
    s->layouts[b] = l;
    pthread_mutex_unlock(&s->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL p_DestroyPipelineLayout(VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks *a)
{
    push_state *s = st();
    pthread_mutex_lock(&s->lock);
    for (layout_rec **pp = &s->layouts[hb((uint64_t)(uintptr_t)layout)]; *pp; pp = &(*pp)->next)
        if ((*pp)->layout == layout) {
            layout_rec *l = *pp;
            *pp = l->next;
            free(l->sets);
            free(l);
            break;
        }
    pthread_mutex_unlock(&s->lock);
    s->destroy_pl(device, layout, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL p_CreateDescriptorUpdateTemplate(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                       const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
    push_state *s = st();
    VkPipelineBindPoint bp = VK_PIPELINE_BIND_POINT_GRAPHICS;
    int push = ci->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS;
    if (push) {
        /* The same entries on the set layout the pipeline layout names: an ordinary set template.
         * The create info is the server's copy (changed in place, as outer layers expect). */
        VkDescriptorUpdateTemplateCreateInfo *w = (VkDescriptorUpdateTemplateCreateInfo *)ci;
        VkDescriptorSetLayout dsl = set_layout(s, ci->pipelineLayout, ci->set);
        if (!dsl) {
            VKB_ERR("push descriptor emulation: template for set %u of an unknown pipeline layout", ci->set);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        bp = ci->pipelineBindPoint;
        w->templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
        w->descriptorSetLayout = dsl;
    }
    VkResult r = s->create_tmpl(device, ci, a, out);
    if (r != VK_SUCCESS || !push) return r;
    tmpl_rec *t = calloc(1, sizeof(*t));
    if (!t) return r;
    t->tmpl = *out;
    t->bind_point = bp;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; i++) t->bindings |= binding_bit(ci->pDescriptorUpdateEntries[i].dstBinding);
    pthread_mutex_lock(&s->lock);
    unsigned b = hb((uint64_t)(uintptr_t)*out);
    t->next = s->tmpls[b];
    s->tmpls[b] = t;
    pthread_mutex_unlock(&s->lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL p_DestroyDescriptorUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate tmpl,
                                                                    const VkAllocationCallbacks *a)
{
    push_state *s = st();
    pthread_mutex_lock(&s->lock);
    for (tmpl_rec **pp = &s->tmpls[hb((uint64_t)(uintptr_t)tmpl)]; *pp; pp = &(*pp)->next)
        if ((*pp)->tmpl == tmpl) {
            tmpl_rec *t = *pp;
            *pp = t->next;
            free(t);
            break;
        }
    pthread_mutex_unlock(&s->lock);
    s->destroy_tmpl(device, tmpl, a);
}

static VkDescriptorSet scratch(push_state *s, VkCommandBuffer cb, VkPipelineLayout layout, uint32_t set)
{
    VkDescriptorSetLayout dsl = set_layout(s, layout, set);
    VkDescriptorSet ds = dsl ? vkb_emu_cb_scratch_set(vkb_emu_cur(), cb, dsl) : VK_NULL_HANDLE;
    if (!ds) {
        static int told;
        if (!__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED))
            VKB_ERR("push descriptor emulation: no set for set %u of pipeline layout %p; push dropped (logged once)", set, (void *)layout);
    }
    return ds;
}

static VKAPI_ATTR void VKAPI_CALL p_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set,
                                                         uint32_t n, const VkWriteDescriptorSet *w)
{
    push_state *s = st();
    VkDescriptorSet ds = scratch(s, cb, layout, set);
    if (!ds) return;
    uint64_t written = 0; /* (a write that runs past its binding into the next ones marks only its first) */
    for (uint32_t i = 0; i < n; i++) written |= binding_bit(w[i].dstBinding);
    carry_over(s, cb, (uint32_t)bp, set, set_layout(s, layout, set), ds, written);
    VkWriteDescriptorSet local[16], *ws = n <= 16 ? local : malloc(n * sizeof(*ws));
    if (!ws) return;
    for (uint32_t i = 0; i < n; i++) {
        ws[i] = w[i];
        ws[i].dstSet = ds;
    }
    vkb_srv_table *t = vkb_srv_current_table();
    t->dt.vkUpdateDescriptorSets(t->device, n, ws, 0, NULL);
    if (ws != local) free(ws);
    s->bind(cb, bp, layout, set, 1, &ds, 0, NULL);
}

static VKAPI_ATTR void VKAPI_CALL p_CmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate tmpl, VkPipelineLayout layout,
                                                                     uint32_t set, const void *data)
{
    push_state *s = st();
    VkPipelineBindPoint bp = VK_PIPELINE_BIND_POINT_GRAPHICS;
    uint64_t written = ~0ull; /* unknown template: every binding counted as pushed */
    pthread_mutex_lock(&s->lock);
    for (tmpl_rec *r = s->tmpls[hb((uint64_t)(uintptr_t)tmpl)]; r; r = r->next)
        if (r->tmpl == tmpl) {
            bp = r->bind_point;
            written = r->bindings;
            break;
        }
    pthread_mutex_unlock(&s->lock);
    VkDescriptorSet ds = scratch(s, cb, layout, set);
    if (!ds) return;
    carry_over(s, cb, (uint32_t)bp, set, set_layout(s, layout, set), ds, written);
    vkb_srv_table *t = vkb_srv_current_table();
    t->dt.vkUpdateDescriptorSetWithTemplate(t->device, ds, tmpl, data);
    s->bind(cb, bp, layout, set, 1, &ds, 0, NULL);
}

static VKAPI_ATTR void VKAPI_CALL p_CmdPushDescriptorSet2(VkCommandBuffer cb, const VkPushDescriptorSetInfo *i)
{
    if (i->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS)
        p_CmdPushDescriptorSet(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, i->layout, i->set, i->descriptorWriteCount, i->pDescriptorWrites);
    if (i->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT)
        p_CmdPushDescriptorSet(cb, VK_PIPELINE_BIND_POINT_COMPUTE, i->layout, i->set, i->descriptorWriteCount, i->pDescriptorWrites);
}

/* vkCmdPushDescriptorSetWithTemplate2 never reaches the server: the client maps it (descriptor.c). */

void vkb_emu_push_install(vkb_srv_table *dev)
{
    if (!(dev->emu->flags & VKB_EMU_PUSH_DESC) || dev->id >= 4096) return;
    push_state *s = calloc(1, sizeof(*s));
    if (!s) return;
    pthread_mutex_init(&s->lock, NULL);
    vkb_dispatch *dt = &dev->dt;
    s->create_dsl = dt->vkCreateDescriptorSetLayout;
    s->create_pl = dt->vkCreatePipelineLayout;
    s->destroy_pl = dt->vkDestroyPipelineLayout;
    s->create_tmpl = dt->vkCreateDescriptorUpdateTemplate;
    s->destroy_tmpl = dt->vkDestroyDescriptorUpdateTemplate;
    s->bind = dt->vkCmdBindDescriptorSets;
    if (!s->create_dsl || !s->create_pl || !s->destroy_pl || !s->create_tmpl || !s->destroy_tmpl || !s->bind) {
        free(s);
        return;
    }
    dt->vkCreateDescriptorSetLayout = p_CreateDescriptorSetLayout;
    dt->vkCreatePipelineLayout = p_CreatePipelineLayout;
    dt->vkDestroyPipelineLayout = p_DestroyPipelineLayout;
    dt->vkCreateDescriptorUpdateTemplate = p_CreateDescriptorUpdateTemplate;
    dt->vkDestroyDescriptorUpdateTemplate = p_DestroyDescriptorUpdateTemplate;
    dt->vkCmdPushDescriptorSet = p_CmdPushDescriptorSet;
    dt->vkCmdPushDescriptorSetWithTemplate = p_CmdPushDescriptorSetWithTemplate;
    dt->vkCmdPushDescriptorSet2 = p_CmdPushDescriptorSet2;
    states[dev->id] = s;
}

void vkb_emu_push_uninstall(vkb_srv_table *dev)
{
    if (dev->id >= 4096 || !states[dev->id]) return;
    push_state *s = states[dev->id];
    vkb_dispatch *dt = &dev->dt;
    dt->vkCreateDescriptorSetLayout = s->create_dsl;
    dt->vkCreatePipelineLayout = s->create_pl;
    dt->vkDestroyPipelineLayout = s->destroy_pl;
    dt->vkCreateDescriptorUpdateTemplate = s->create_tmpl;
    dt->vkDestroyDescriptorUpdateTemplate = s->destroy_tmpl;
    dt->vkCmdPushDescriptorSet = dev->real.vkCmdPushDescriptorSet;
    dt->vkCmdPushDescriptorSetWithTemplate = dev->real.vkCmdPushDescriptorSetWithTemplate;
    dt->vkCmdPushDescriptorSet2 = dev->real.vkCmdPushDescriptorSet2;
    for (int i = 0; i < MAP_BUCKETS; i++) {
        while (s->layouts[i]) {
            layout_rec *l = s->layouts[i];
            s->layouts[i] = l->next;
            free(l->sets);
            free(l);
        }
        while (s->tmpls[i]) {
            tmpl_rec *t = s->tmpls[i];
            s->tmpls[i] = t->next;
            free(t);
        }
        while (s->dsls[i]) {
            dsl_rec *d = s->dsls[i];
            s->dsls[i] = d->next;
            free(d->b);
            free(d);
        }
    }
    pthread_mutex_destroy(&s->lock);
    free(s);
    states[dev->id] = NULL;
}
