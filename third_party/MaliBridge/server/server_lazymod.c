/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The driver's shader modules only while a pipeline is made (RAM batch 1). A module the app keeps alive costs
 * the driver's own copy of it (its SPIR-V and the driver's parse of it: +15.9 MB of the server's heap for 617 modules of
 * 10.6 MB on the Mali-G925) for as long as it lives, and Steam's pre-cache replayers and some games keep 5-31 k alive.
 * Nothing needs the driver's module between pipelines: the code is in the server's store already (server_codestore.c).
 *
 * The very bottom of a device's dispatch, just above the SPIR-V lowering and the driver-object notes (server_promote.c,
 * server_children.c), so every layer's modules and pipelines pass through it:
 *   vkCreateShaderModule      keeps a reference to the code (the final code, every layer's rewrite done) and returns a
 *                             handle of its own (an address of the server's, so it never equals a live driver handle);
 *   vkCreateGraphicsPipelines / vkCreateComputePipelines (pipeline libraries included)
 *                             each stage naming one of these handles gets a driver module made from the code right before
 *                             the driver's call and destroyed right after it (one per distinct module per call); pipekeep
 *                             already makes its variants this way, and a pipeline stays valid after its modules go;
 *   vkGetShaderModuleIdentifierEXT  the driver's identifier of the code (vkGetShaderModuleCreateInfoIdentifierEXT: the same
 *                             identifier the module would have), no module made;
 *   vkDestroyShaderModule     lets go of the code.
 * A module made with allocation callbacks or a chain on its create info, and handles this layer did not make, pass to
 * the driver as before. Off on a device that enabled an extension that takes modules elsewhere (ray tracing pipelines,
 * device generated commands, shader enqueue, data graphs), with VKBRIDGE_LAZY_MODULES=0, and with VKBRIDGE_EXIT_CHILDREN
 * untouched either way. Its cost: one driver module creation (a copy and a parse, tens of us) per pipeline for a module
 * used by several pipelines (DXVK and vkd3d-proton make one module per pipeline anyway), against a compile of 10-100 ms.
 * One line per device says what is on.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct lz_dev {
    VkDevice dev;
    uint32_t id;
    PFN_vkCreateShaderModule create_module;
    PFN_vkDestroyShaderModule destroy_module;
    PFN_vkCreateGraphicsPipelines create_gfx;
    PFN_vkCreateComputePipelines create_comp;
    PFN_vkGetShaderModuleIdentifierEXT get_ident;
    PFN_vkGetShaderModuleCreateInfoIdentifierEXT get_ci_ident;
    struct lz_mod *mods; /* its live modules (a dying client's are let go with the device) */
    uint64_t live, made;
    int dead; /* its device is gone: a compile runner's late return makes no driver call through it (the record is kept) */
    struct lz_dev *next;
} lz_dev;

typedef struct lz_mod {
    lz_dev *d;
    vkb_code *code;
    VkShaderModuleCreateFlags flags;
    struct lz_mod *prev, *next;
} lz_mod;

/* One lock: module creates and destroys and the lookups of a pipeline's stages (short, no driver call under it). */
static pthread_mutex_t lz_lock = PTHREAD_MUTEX_INITIALIZER;
static lz_dev *lz_devs, *lz_dead; /* devices; ended devices' records (never freed: a late return may still read one) */
/* The live handles: open addressing, linear probing, backward-shift deletion; 0 = empty */
static uintptr_t *lz_set;
static size_t lz_cap, lz_n;
static uint64_t lz_live_total;

static size_t lz_pos(uintptr_t v) { return (size_t)(((uint64_t)v * 0x9E3779B97F4A7C15ull) >> 17) & (lz_cap - 1); }

static int set_has_locked(uintptr_t v)
{
    if (!lz_cap) return 0;
    for (size_t i = lz_pos(v);; i = (i + 1) & (lz_cap - 1)) {
        if (!lz_set[i]) return 0;
        if (lz_set[i] == v) return 1;
    }
}

static int set_add_locked(uintptr_t v)
{
    if ((lz_n + 1) * 2 > lz_cap) {
        size_t cap = lz_cap ? lz_cap * 2 : 4096;
        uintptr_t *s = calloc(cap, sizeof(*s));
        if (!s) return 0;
        uintptr_t *old = lz_set;
        size_t ocap = lz_cap;
        lz_set = s, lz_cap = cap;
        for (size_t i = 0; i < ocap; i++)
            if (old[i]) {
                size_t j = lz_pos(old[i]);
                while (lz_set[j]) j = (j + 1) & (lz_cap - 1);
                lz_set[j] = old[i];
            }
        free(old);
    }
    size_t i = lz_pos(v);
    while (lz_set[i]) i = (i + 1) & (lz_cap - 1);
    lz_set[i] = v;
    lz_n++;
    return 1;
}

static void set_del_locked(uintptr_t v)
{
    if (!lz_cap) return;
    size_t i = lz_pos(v);
    while (lz_set[i] && lz_set[i] != v) i = (i + 1) & (lz_cap - 1);
    if (!lz_set[i]) return;
    lz_set[i] = 0;
    lz_n--;
    for (size_t j = (i + 1) & (lz_cap - 1); lz_set[j]; j = (j + 1) & (lz_cap - 1)) {
        size_t h = lz_pos(lz_set[j]);
        /* move it back when its home is not within (i, j] */
        if ((j > i && (h <= i || h > j)) || (j < i && (h <= i && h > j))) {
            lz_set[i] = lz_set[j];
            lz_set[j] = 0;
            i = j;
        }
    }
}

static lz_dev *dev_find_locked(VkDevice dev)
{
    for (lz_dev *d = lz_devs; d; d = d->next)
        if (d->dev == dev) return d;
    return NULL;
}

static lz_dev *dev_find(VkDevice dev)
{
    pthread_mutex_lock(&lz_lock);
    lz_dev *d = dev_find_locked(dev);
    pthread_mutex_unlock(&lz_lock);
    return d; /* lives until its device's teardown, after the device's last call */
}

/* The module's code with a reference taken (the caller lets it go), or NULL: not one of this layer's handles. */
static vkb_code *code_of(VkShaderModule m, VkShaderModuleCreateFlags *flags)
{
    if (!m) return NULL;
    vkb_code *c = NULL;
    pthread_mutex_lock(&lz_lock);
    if (set_has_locked((uintptr_t)m)) {
        lz_mod *lm = (lz_mod *)(uintptr_t)m;
        c = vkb_code_ref(lm->code);
        if (flags) *flags = lm->flags;
    }
    pthread_mutex_unlock(&lz_lock);
    return c;
}

static VKAPI_ATTR VkResult VKAPI_CALL lz_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a,
                                                           VkShaderModule *out)
{
    lz_dev *d = dev_find(device);
    if (!d) return VK_ERROR_INITIALIZATION_FAILED;
    if (a || ci->pNext || !ci->pCode || ci->codeSize < 20) return d->create_module(device, ci, a, out); /* the driver's, as before */
    lz_mod *m = calloc(1, sizeof(*m));
    if (m) m->code = vkb_code_put(ci->pCode, ci->codeSize);
    if (!m || !m->code) {
        free(m);
        return d->create_module(device, ci, a, out);
    }
    m->d = d;
    m->flags = ci->flags;
    pthread_mutex_lock(&lz_lock);
    int ok = set_add_locked((uintptr_t)m);
    if (ok) {
        m->next = d->mods;
        if (d->mods) d->mods->prev = m;
        d->mods = m;
        d->live++;
        lz_live_total++;
    }
    pthread_mutex_unlock(&lz_lock);
    if (!ok) {
        vkb_code_unref(m->code);
        free(m);
        return d->create_module(device, ci, a, out);
    }
    *out = (VkShaderModule)(uintptr_t)m;
    return VK_SUCCESS;
}

/* Under lz_lock: the module off the set and its device's list (the caller lets its code go and frees it). */
static void mod_unlink_locked(lz_mod *m)
{
    set_del_locked((uintptr_t)m);
    if (m->prev) m->prev->next = m->next;
    else m->d->mods = m->next;
    if (m->next) m->next->prev = m->prev;
    m->d->live--;
    lz_live_total--;
}

static VKAPI_ATTR void VKAPI_CALL lz_DestroyShaderModule(VkDevice device, VkShaderModule module, const VkAllocationCallbacks *a)
{
    if (!module) return;
    lz_mod *m = NULL;
    pthread_mutex_lock(&lz_lock);
    lz_dev *d = dev_find_locked(device);
    if (set_has_locked((uintptr_t)module)) {
        m = (lz_mod *)(uintptr_t)module;
        mod_unlink_locked(m);
    }
    pthread_mutex_unlock(&lz_lock);
    if (m) {
        vkb_code_unref(m->code);
        free(m);
    } else if (d) {
        d->destroy_module(device, module, a);
    }
}

/* The driver's modules made for one pipeline call: one per distinct module of this layer's */
typedef struct {
    VkShaderModule mine, drv;
} lz_swap;

typedef struct {
    lz_swap *s;
    uint32_t n, cap;
    VkResult r;
} lz_call;

/* The driver's module for a stage's module (VK_NULL_HANDLE: not this layer's, left as it is). */
static VkShaderModule drv_module(lz_dev *d, lz_call *c, VkShaderModule m)
{
    if (!m || c->r != VK_SUCCESS) return VK_NULL_HANDLE;
    for (uint32_t i = 0; i < c->n; i++)
        if (c->s[i].mine == m) return c->s[i].drv;
    VkShaderModuleCreateFlags flags = 0;
    vkb_code *code = code_of(m, &flags);
    if (!code) return VK_NULL_HANDLE;
    if (c->n == c->cap) {
        uint32_t cap = c->cap ? c->cap * 2 : 8;
        lz_swap *s = realloc(c->s, cap * sizeof(*s));
        if (!s) {
            vkb_code_unref(code);
            c->r = VK_ERROR_OUT_OF_HOST_MEMORY;
            return VK_NULL_HANDLE;
        }
        c->s = s, c->cap = cap;
    }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, flags, vkb_code_size(code), vkb_code_words(code)};
    VkShaderModule drv = VK_NULL_HANDLE;
    c->r = d->create_module(d->dev, &ci, NULL, &drv);
    vkb_code_unref(code); /* the driver has its own copy of the code now */
    if (c->r != VK_SUCCESS) return VK_NULL_HANDLE;
    c->s[c->n++] = (lz_swap){m, drv};
    __atomic_add_fetch(&d->made, 1, __ATOMIC_RELAXED);
    return drv;
}

static void call_end(lz_dev *d, lz_call *c)
{
    for (uint32_t i = 0; i < c->n && !__atomic_load_n(&d->dead, __ATOMIC_ACQUIRE); i++) d->destroy_module(d->dev, c->s[i].drv, NULL);
    free(c->s);
}

/* VKBRIDGE_TEST_DRIVER_PIPELINE_FAIL=<VkResult> (host tests, host/failleak_test.sh): the driver's pipeline call answers that
 * result at the very bottom (its modules made and destroyed as for a real call), as Imagination's driver answers
 * VK_ERROR_UNKNOWN for some of No Man's Sky's pipelines; every layer above runs its failure path.
 * VKBRIDGE_TEST_DRIVER_FAIL_KEEP_KB=<KB>: each refusal also keeps that much memory for good (Imagination's driver: ~2 MB). */
static VkResult test_driver_fail(void)
{
    static int v = 1;
    if (v == 1) {
        const char *e = getenv("VKBRIDGE_TEST_DRIVER_PIPELINE_FAIL");
        v = e && *e ? atoi(e) : 0;
    }
    return v < 0 ? (VkResult)v : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL lz_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                                const VkGraphicsPipelineCreateInfo *infos, const VkAllocationCallbacks *a,
                                                                VkPipeline *out)
{
    lz_dev *d = dev_find(device);
    if (!d) return VK_ERROR_INITIALIZATION_FAILED;
    size_t stages = 0;
    int any = 0;
    for (uint32_t i = 0; i < n; i++) {
        stages += infos[i].stageCount;
        for (uint32_t s = 0; s < infos[i].stageCount && !any; s++) any = infos[i].pStages[s].module != VK_NULL_HANDLE;
    }
    if (!any) return d->create_gfx(device, cache, n, infos, a, out);
    /* the create infos as given, their stage arrays copied with the driver's modules in */
    VkGraphicsPipelineCreateInfo *c = malloc(n * sizeof(*c) + stages * sizeof(VkPipelineShaderStageCreateInfo));
    if (!c) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkPipelineShaderStageCreateInfo *st = (VkPipelineShaderStageCreateInfo *)(c + n);
    lz_call call = {NULL, 0, 0, VK_SUCCESS};
    memcpy(c, infos, n * sizeof(*c));
    for (uint32_t i = 0; i < n; i++) {
        if (!infos[i].stageCount) continue;
        memcpy(st, infos[i].pStages, infos[i].stageCount * sizeof(*st));
        for (uint32_t s = 0; s < infos[i].stageCount; s++) {
            VkShaderModule drv = drv_module(d, &call, st[s].module);
            if (drv) st[s].module = drv;
        }
        c[i].pStages = st;
        st += infos[i].stageCount;
    }
    VkResult r = call.r;
    if (r == VK_SUCCESS && test_driver_fail()) {
        r = test_driver_fail();
        static long keep_kb = -1; /* VKBRIDGE_TEST_DRIVER_FAIL_KEEP_KB: the driver keeps that much per refusal, as Imagination's ~2 MB */
        if (keep_kb < 0) {
            const char *e = getenv("VKBRIDGE_TEST_DRIVER_FAIL_KEEP_KB");
            keep_kb = e && *e ? atol(e) : 0;
        }
        if (keep_kb > 0) {
            static void *volatile kept;
            char *k = malloc((size_t)keep_kb << 10);
            if (k) {
                memset(k, 0x5a, (size_t)keep_kb << 10); /* resident; never freed (the driver's leak) */
                *(void **)k = kept;
                kept = k;
            }
        }
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
    } else if (r == VK_SUCCESS) r = d->create_gfx(device, cache, n, c, a, out);
    else
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
    call_end(d, &call);
    free(c);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL lz_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                               const VkComputePipelineCreateInfo *infos, const VkAllocationCallbacks *a,
                                                               VkPipeline *out)
{
    lz_dev *d = dev_find(device);
    if (!d) return VK_ERROR_INITIALIZATION_FAILED;
    int any = 0;
    for (uint32_t i = 0; i < n && !any; i++) any = infos[i].stage.module != VK_NULL_HANDLE;
    if (!any) return d->create_comp(device, cache, n, infos, a, out);
    VkComputePipelineCreateInfo one, *c = n == 1 ? &one : malloc(n * sizeof(*c));
    if (!c) return VK_ERROR_OUT_OF_HOST_MEMORY;
    memcpy(c, infos, n * sizeof(*c));
    lz_call call = {NULL, 0, 0, VK_SUCCESS};
    for (uint32_t i = 0; i < n; i++) {
        VkShaderModule drv = drv_module(d, &call, c[i].stage.module);
        if (drv) c[i].stage.module = drv;
    }
    VkResult r = call.r;
    if (r == VK_SUCCESS) r = d->create_comp(device, cache, n, c, a, out);
    else
        for (uint32_t i = 0; out && i < n; i++) out[i] = VK_NULL_HANDLE;
    call_end(d, &call);
    if (c != &one) free(c);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL lz_GetShaderModuleIdentifierEXT(VkDevice device, VkShaderModule module, VkShaderModuleIdentifierEXT *id)
{
    lz_dev *d = dev_find(device);
    if (!d) return;
    VkShaderModuleCreateFlags flags = 0;
    vkb_code *code = code_of(module, &flags);
    if (!code) {
        d->get_ident(device, module, id);
        return;
    }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, flags, vkb_code_size(code), vkb_code_words(code)};
    if (d->get_ci_ident) {
        d->get_ci_ident(device, &ci, id);
    } else { /* (the extension has both; for safety) a module of the driver's for the question */
        VkShaderModule drv = VK_NULL_HANDLE;
        if (d->create_module(device, &ci, NULL, &drv) == VK_SUCCESS) {
            d->get_ident(device, drv, id);
            d->destroy_module(device, drv, NULL);
        } else if (id) {
            id->identifierSize = 0;
        }
    }
    vkb_code_unref(code);
}

/* Extensions whose calls name shader modules outside the calls above: the device keeps the driver's modules. */
static const char *const lz_other_users[] = {"VK_KHR_ray_tracing_pipeline", "VK_NV_ray_tracing", "VK_AMDX_shader_enqueue",
                                             "VK_NV_device_generated_commands", "VK_NV_device_generated_commands_compute",
                                             "VK_ARM_data_graph", "VK_HUAWEI_subpass_shading"};

void vkb_lazy_device_init(vkb_srv_table *t, const VkDeviceCreateInfo *ci)
{
    vkb_dispatch *r = &t->real;
    const char *e = vkb_srv_env("VKBRIDGE_LAZY_MODULES"), *why = NULL;
    char whyb[96];
    if (e && !strcmp(e, "0")) why = "VKBRIDGE_LAZY_MODULES=0";
    for (uint32_t i = 0; !why && ci && i < ci->enabledExtensionCount; i++)
        for (size_t k = 0; k < sizeof(lz_other_users) / sizeof(*lz_other_users); k++)
            if (ci->ppEnabledExtensionNames[i] && !strcmp(ci->ppEnabledExtensionNames[i], lz_other_users[k])) {
                snprintf(whyb, sizeof(whyb), "it enabled %s", lz_other_users[k]);
                why = whyb;
                break;
            }
    if (!why && (!r->vkCreateShaderModule || !r->vkDestroyShaderModule || !r->vkCreateGraphicsPipelines || !r->vkCreateComputePipelines))
        why = "the driver's entry points are missing";
    lz_dev *d = why ? NULL : calloc(1, sizeof(*d));
    if (!why && !d) why = "out of memory";
    if (why)
        VKB_INFO("shader modules of pid %d's device: the driver's kept as long as the app's (%s); their code kept %s", t->proc ? t->proc->pid : 0,
                 why, vkb_code_shared() ? "once per distinct code, shared (off: VKBRIDGE_SHARED_CODE=0)" : "a copy per holder (VKBRIDGE_SHARED_CODE=0)");
    else
        VKB_INFO("shader modules of pid %d's device: the driver's made only while a pipeline is made (off: VKBRIDGE_LAZY_MODULES=0); their code "
                 "kept %s", t->proc ? t->proc->pid : 0,
                 vkb_code_shared() ? "once per distinct code, shared (off: VKBRIDGE_SHARED_CODE=0)" : "a copy per holder (VKBRIDGE_SHARED_CODE=0)");
    if (!d) return;
    d->dev = t->device;
    d->create_module = r->vkCreateShaderModule;
    d->destroy_module = r->vkDestroyShaderModule;
    d->create_gfx = r->vkCreateGraphicsPipelines;
    d->create_comp = r->vkCreateComputePipelines;
    d->get_ident = r->vkGetShaderModuleIdentifierEXT;
    d->get_ci_ident = r->vkGetShaderModuleCreateInfoIdentifierEXT;
    t->real.vkCreateShaderModule = lz_CreateShaderModule;
    t->real.vkDestroyShaderModule = lz_DestroyShaderModule;
    t->real.vkCreateGraphicsPipelines = lz_CreateGraphicsPipelines;
    t->real.vkCreateComputePipelines = lz_CreateComputePipelines;
    if (d->get_ident) t->real.vkGetShaderModuleIdentifierEXT = lz_GetShaderModuleIdentifierEXT;
    pthread_mutex_lock(&lz_lock);
    d->next = lz_devs;
    lz_devs = d;
    pthread_mutex_unlock(&lz_lock);
}

/* The device's end (the app's destroy, or the clean-up of a client that went): the modules left alive let go of their
 * code; none of them is a driver module, so nothing is left to the driver. */
void vkb_lazy_device_destroy(vkb_srv_table *t, int by_cleanup)
{
    pthread_mutex_lock(&lz_lock);
    lz_dev **pp = &lz_devs;
    while (*pp && (*pp)->dev != t->device) pp = &(*pp)->next;
    lz_dev *d = *pp;
    if (d) *pp = d->next;
    lz_mod *list = NULL;
    unsigned long left = 0;
    if (d) {
        for (lz_mod *m = d->mods; m; m = m->next) set_del_locked((uintptr_t)m), left++;
        list = d->mods;
        d->mods = NULL;
        lz_live_total -= d->live;
        d->live = 0;
        __atomic_store_n(&d->dead, 1, __ATOMIC_RELEASE);
        d->next = lz_dead;
        lz_dead = d;
    }
    pthread_mutex_unlock(&lz_lock);
    if (!d) return;
    for (lz_mod *m = list, *nx; m; m = nx) {
        nx = m->next;
        vkb_code_unref(m->code);
        free(m);
    }
    if (left)
        VKB_INFO("device %u: the code of %lu shader module(s) its %s did not destroy let go (none of them a driver module)", t->id, left,
                 by_cleanup ? "process" : "app");
    if (t->real.vkCreateShaderModule == lz_CreateShaderModule) t->real.vkCreateShaderModule = d->create_module;
    if (t->real.vkDestroyShaderModule == lz_DestroyShaderModule) t->real.vkDestroyShaderModule = d->destroy_module;
    if (t->real.vkCreateGraphicsPipelines == lz_CreateGraphicsPipelines) t->real.vkCreateGraphicsPipelines = d->create_gfx;
    if (t->real.vkCreateComputePipelines == lz_CreateComputePipelines) t->real.vkCreateComputePipelines = d->create_comp;
    if (t->real.vkGetShaderModuleIdentifierEXT == lz_GetShaderModuleIdentifierEXT) t->real.vkGetShaderModuleIdentifierEXT = d->get_ident;
}

uint64_t vkb_lazy_modules_live(void) { return __atomic_load_n(&lz_live_total, __ATOMIC_RELAXED); }
