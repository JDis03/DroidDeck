/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * SPIR-V fixes for Mali's shader compiler, applied to every module the app hands the driver.
 *
 * DXVK (1.7.3 and later) guards texture reads with OpSelect(cond, texel, vec4(0)) where cond is an
 * OpConstantComposite of OpSpecConstantTrue/False. Mali's compiler folds that composite as if it
 * were a plain constant - taking the spec constants at their default - and every texture reads
 * black. Declaring the composite OpSpecConstantComposite (same operands, same length) keeps it
 * specializable and the fold away. Found by leegao (bionic-vulkan-wrapper issue #93,
 * "OpCompositeConstant" write-up, 2025-08-10); another stack patches the same pattern.
 *
 * The code is patched in place: it lives in the server's receive buffer (vkCreateShaderModule's
 * pCode, or a VkShaderModuleCreateInfo chained to a pipeline stage), so nothing is copied.
 * On for ARM GPUs; VKBRIDGE_SPIRV_FIX=1/0 forces it (host tests).
 *
 * Also here, for the same GPUs and Samsung's Xclipse: Mali (r44) fails to build a compute pipeline
 * whose layout holds immutable YCbCr samplers (VK_ERROR_INITIALIZATION_FAILED), and gamescope's
 * compositing layout has 16 of them; the Xclipse 960 fails the same pipelines with
 * VK_ERROR_UNKNOWN (135 of gamescope's 144, every game black with sound, MaliBridge#20). In compute
 * bindings they are replaced by one plain linear sampler: RGB content composites as before; only
 * NV12 surfaces (video) lose their YCbCr conversion. VKBRIDGE_YCBCR_SWAP=1/0 forces it. On every
 * GPU the samplers that stay are counted per layout, so the first compute pipeline the driver
 * refuses is logged with the number its layout holds (vkb_spvfix_compute_failed, from the crash
 * guard, which sees every pipeline's result already). VKBRIDGE_FAKE_MISSING=ycbcrcompute (host
 * tests) imitates the refusal beneath every layer (vkb_spvfix_fake_init).
 *
 * And: geometry and tessellation shaders get their loose per-vertex built-ins folded into
 * gl_PerVertex blocks (spirv_pervertex.c); loose ones crash Mali's compiler (tablet run 8, Steam's
 * first Zink pipeline). Those modules are rewritten into new code, not in place.
 *
 * And, with its own switch: workgroup variables declared with an initializer zeroed by one invocation
 * of each workgroup (spirv_wgzero.h): Mali's own initialization of them cost Crash Bandicoot 4's
 * DXVK 3.x compute shaders 69 of 186 ms of GPU time a frame. On for ARM GPUs; VKBRIDGE_WG_ZERO=1/0
 * forces it.
 * It runs after wg_init (spirv_wginit.h), which spreads the zeroing over the invocations (loops for big
 * and specialization-constant sizes too), and takes only the modules wg_init leaves (a compute entry
 * sharing a function with another, a variable of a type it cannot zero, too many of them).
 *
 * And, with its own switch: an optimization barrier after every left shift by a constant
 * (spirv_shlbarrier.c, Lee Gao's MaliOptimizationBarrierPass): Mali's compiler folds such a shift
 * into the memory accesses around it and can turn them speculative - GPU faults, a lost device.
 * On for ARM GPUs (as in bionic-vulkan-wrapper, where it is on by default for Arm and Qualcomm);
 * VKBRIDGE_SHL_BARRIER=1/0 forces it (on a host GPU it alone installs these wrappers, without the
 * fixes above). Its output is named by the code it came from (vkb_errata_spv_origin), so the hang
 * detector's dumps and stuck-pipeline lists keep their names.
 *
 * And, off unless asked for (VKBRIDGE_SHARED_BARRIER=1 or 2, a per-game preset key): workgroup
 * barriers between shared-memory writes and the reads after them in compute shaders
 * (spirv_shmbarrier.c; 2 also inside workgroup-uniform ifs and loops, spirv_uniform.c), for games whose shaders count on 32-wide subgroups in lockstep where
 * Mali's are 16 wide (Resident Evil 2's occlusion culling). Its output is named by the code it
 * came from too.
 *
 * And, off unless asked for (VKBRIDGE_WAVE32=1, a per-game preset key; on only where the GPU's
 * subgroups are narrower than 32, =force anywhere): compute shaders whose subgroup operations
 * count on 32 lanes get virtual 32-lane subgroups done through shared memory (spirv_wave32.c),
 * for D3D12 games made for 32-wide waves. After shm_barrier; named by the code it came from too.
 *
 * And, on Huawei's GPUs only (vendor 0x19E5, VKBRIDGE_SPIRV_INLINE=1/0 forces it): functions that take a descriptor (sampler, image: a pointer
 * to UniformConstant) are inlined at their calls (spirv_inline.c); the BiSheng compiler crashes on a descriptor picked by a runtime index and
 * passed into a function (gamescope's composite shaders). Mali (0x13B5) and every other GPU get their modules as before.
 *
 * And, with its own switch: Workgroup (shared) memory indices kept inside their variable (spirv_wlsguard.h, wls_guard): on Mali an
 * index past the end of a shared array faults the GPU job (Silent Hill 2's h-0fe893eb reads s[0x400001FF] in lane 0; the X820's
 * MediaTek driver hides the fault as a queue re-creation with the output unwritten). Each such array grows by one element and its
 * non-provable indices become UMin(idx, N); in-range indices are unchanged. Before wg_init/wg_zero (they zero the padded array).
 * Off unless asked for: VKBRIDGE_WLS_GUARD=1/audit (audit: the counts logged, no module changed), a per-game preset key.
 *
 * And, with its own switch: a descriptor loaded in a loop and used where the loop is left gets its own access chain and load
 * in the using block (spirv_remat.h): Mali's compiler faults on it (Silent Hill 2's compute shaders, Mali-G925 tablet / S10+). On
 * for ARM GPUs; VKBRIDGE_SPIRV_REMAT=1/0 forces it. Modules without the pattern are not touched.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "server_emu.h"
#include "server_errata.h"
#include "server_nmsenc.h"
#include "spirv_selarr.h"
#include "spirv_spillremat.h"
#include "spirv_pervertex.h"
#include "spirv_shlbarrier.h"
#include "spirv_wginit.h"
#include "spirv_wlsguard.h"
#include "spirv_lockstep.h"
#include "spirv_shmbarrier.h"
#include "spirv_wave32.h"
#include "spirv_wgzero.h"
#include "spirv_remat.h"
#include "spirv_robustssbo.h"
#include "spirv_livesamples.h"
#include "spirv_inline.h"
#include "spirv_primid.h"
#include "spirv_unpackhalf.h"
#include "spirv_tesslevel.h"
#include "server_lowva.h"
#include "spirv_re4cull.h"

#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OP_SPEC_CONSTANT_TRUE 48
#define OP_SPEC_CONSTANT_FALSE 49
#define OP_SPEC_CONSTANT 50
#define OP_SPEC_CONSTANT_COMPOSITE 51
#define OP_SPEC_CONSTANT_OP 52
#define OP_CONSTANT_COMPOSITE 44
#define OP_FUNCTION 54

/* The last modules created, kept so a pipeline the driver refuses can be dumped for a look
 * (<pipeline cache dir>/failed-<process>-<pid>-d<device>-<n>-<stage>.spv, dump_code): the driver says nothing about why. */
#define KEEP 64
static pthread_mutex_t dump_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct kept_module {
    VkShaderModule module;
    vkb_code *code; /* a reference to the server's one copy (server_codestore.c) */
} kept_module;

typedef struct vkb_spvfix {
    PFN_vkCreateShaderModule create_module;
    PFN_vkCreateGraphicsPipelines create_gfx;
    PFN_vkCreateComputePipelines create_compute;
    unsigned long patched; /* composites changed, for the log */
    pthread_mutex_t lock;
    kept_module kept[KEEP];
    unsigned next_kept, dumped;
    PFN_vkCreateSampler create_sampler;
    PFN_vkDestroySampler destroy_sampler;
    PFN_vkCreateDescriptorSetLayout create_dsl;
    VkSampler ycbcr[64]; /* samplers created with a YCbCr conversion */
    unsigned nycbcr;
    VkSampler plain;     /* their stand-in in compute layouts */
    int ycbcr_swap;      /* VKBRIDGE_YCBCR_SWAP: the stand-in used (else the samplers are only counted) */
    PFN_vkDestroyDescriptorSetLayout destroy_dsl;
    PFN_vkCreatePipelineLayout create_pl;
    PFN_vkDestroyPipelineLayout destroy_pl;
    struct ycbcr_layout {
        uint64_t layout;
        unsigned n;
    } dsl_y[64], pl_y[64]; /* set and pipeline layouts that reached the driver with YCbCr compute samplers, how many */
    unsigned ndsl_y, npl_y;
    int told_fail;         /* the first refused compute pipeline logged */
    uint64_t refused[64];  /* refused compute pipelines already named (module ^ specialization hash; under lock) */
    unsigned nrefused;
    int fixes;           /* VKBRIDGE_SPIRV_FIX: the composites, per-vertex blocks, YCbCr samplers */
    int pervertex_fold;  /* the per-vertex block fold (off on Arm's driverID over a GPU that is not Arm's: Maleoon) */
    int shl;             /* VKBRIDGE_SHL_BARRIER: barriers after constant left shifts */
    int wgzero;          /* VKBRIDGE_WG_ZERO: workgroup variable initializers done by one invocation */
    int inl;             /* VKBRIDGE_SPIRV_INLINE: functions taking a descriptor inlined (Huawei's BiSheng compiler, vendor 0x19E5 only) */
    unsigned long inl_modules, inl_calls;
    int primid;          /* VKBRIDGE_SPIRV_PRIMID: duplicate PrimitiveId inputs made one (Huawei Maleoon refuses the module, vendor 0x19E5 only) */
    unsigned long pid_modules;
    int uhalf;           /* VKBRIDGE_UNPACK_HALF: UnpackHalf2x16(v & 0xFFFF).x without its mask (spirv_unpackhalf.h; Arm's driver on Arm's GPUs) */
    int uhalf_imitate;   /* VKBRIDGE_TEST_UNPACK_HALF=1 (host tests): a driver that gets it wrong, beneath every rewrite */
    unsigned long uhalf_modules;
    int w3sel;           /* VKBRIDGE_W3_SELARR: The Witcher 3's terrain fragment shaders' derivatives (spirv_selarr.h; Arm 5th gen) */
    unsigned w3sel_parts; /* spirv_selarr.h parts: DERIV; + ARRAYS with VKBRIDGE_W3_SELARR_ARRAYS=1 (host tests) */
    unsigned long w3sel_modules, w3sel_told;
    int sprm;            /* VKBRIDGE_SPILLREMAT: listed, device-timed modules' long-lived read-only values made again near far uses (spirv_spillremat.h) */
    int sprm_unconfirmed; /* VKBRIDGE_SPILLREMAT_UNCONFIRMED=1: rows not yet confirmed on both tablets run too (test builds) */
    unsigned long sprm_modules, sprm_told;
    int remat;           /* VKBRIDGE_SPIRV_REMAT: descriptors loaded in a loop re-made where the loop is left */
    int rssbo;           /* VKBRIDGE_SPV_ROBUST_SSBO=1: an out-of-range storage-buffer read gives 0 (spirv_robustssbo.h; off unless a preset asks) */
    unsigned long rssbo_modules, rssbo_loads, rssbo_stores, rssbo_left;
    int rimage;          /* VKBRIDGE_SPV_ROBUST_IMAGE: an image / texel-buffer read past its size gives 0 (spirv_robustssbo.h; off unless asked).
                          * 1 every module, 2 compute modules only, 3 graphics modules only (a halving arm) */
    unsigned long rimage_modules, rimage_reads, rimage_left, rimage_stage_skipped;
    const uint64_t *ls_only; /* VKBRIDGE_SPV_LIVE_SAMPLES_ONLY: the pass only on these modules (the game's names, vkb_spv_app_hash); NULL = all */
    unsigned ls_only_n;
    unsigned long ls_skipped; /* modules the list left out (the pass would have looked at them) */
    int livesamples;     /* VKBRIDGE_SPV_LIVE_SAMPLES=1: data-driven textures read by live pixels only (spirv_livesamples.h; off unless a preset asks) */
    unsigned long ls_modules, ls_reads;
    int hclamp;          /* VKBRIDGE_SPV_HEAP_CLAMP=1: bindless indices clamped to the layouts' maximum (spirv_robustssbo.h, H1; off unless a preset asks) */
    uint32_t hc_max[11]; /* per VkDescriptorType: the largest variable-count descriptorCount of this device's set layouts */
    unsigned long hc_modules, hc_clamped, hc_left;
    unsigned long remat_modules, remat_uses;
    int tesslvl;         /* VKBRIDGE_TESS_LEVEL_COPY: a TCS's read-back of its tess levels reads a private copy (spirv_tesslevel.h) */
    unsigned long tl_modules, tl_loads;
    unsigned long wgz_modules, wgz_vars;
    unsigned long shl_modules, shl_barriers, shl_seen;
    int wginit;          /* VKBRIDGE_WG_INIT: workgroup memory zeroed by the shader, not by initializers */
    unsigned long wginit_modules;
    int wlsguard;        /* VKBRIDGE_WLS_GUARD: Workgroup indices bounded (1), or only counted and logged (2: audit) */
    unsigned long wls_modules, wls_bounded, wls_skipped, wls_padded, wls_left;
    uint64_t wls_seen[256]; /* app hashes already logged (a small open set; a full set stops the per-module lines) */
    int shm;             /* VKBRIDGE_SHARED_BARRIER: barriers between shared-memory writes and reads
                            (1: at the top level, 2: also inside workgroup-uniform ifs and loops) */
    int shm_dump;        /* VKBRIDGE_SHARED_BARRIER_DUMP=1: the compute modules with shared memory saved */
    unsigned long shm_inside, shm_constructs, shm_uniform;
    unsigned long shm_modules, shm_control, shm_memory, shm_seen, shm_shared, shm_subgroup, shm_saved;
    unsigned long shm_adapts, shm_anysize; /* of shm_shared: the subgroup operations adapt to the size / only BroadcastFirst, Elect */
    unsigned long dump_max;                /* VKBRIDGE_SHARED_BARRIER_DUMP_MAX: at most this many saved (default 1024) */
    int wave32;                            /* VKBRIDGE_WAVE32: 32-lane subgroups emulated in compute shaders */
    unsigned shared_limit, hw_subgroup;    /* maxComputeSharedMemorySize, the GPU's subgroup size */
    unsigned long w32_seen, w32_fixed, w32_adapts, w32_anysize, w32_modules, w32_ops, w32_barriers, w32_left;
    int wave32_audit;                      /* VKBRIDGE_WAVE32=audit: the same analysis, logged, no module changed */
    unsigned long w32a_seen, w32a_would, w32a_left, w32a_apart;
    char *shm_only, *shm_skip;             /* VKBRIDGE_SHARED_BARRIER_ONLY / _SKIP: app hashes (or their first hex digits) */
    int shm_only_lock;                     /* "lockstep" in VKBRIDGE_SHARED_BARRIER_ONLY: also every module the lockstep rewrite
                                            * takes (named by its code's shape, not its hash: another DXVK build gives the same
                                            * shader another hash; RE3 on Proton Experimental vs DroidDeck-Proton, 11-14) */
    char *shm_lockstep;                    /* VKBRIDGE_SHARED_BARRIER_LOCKSTEP: app hashes whose strided loops get a uniform
                                              trip count first (spirv_lockstep.h), or "all" */
    unsigned long shm_lock_modules, shm_lock_loops;
    unsigned long shm_lock_left, shm_lock_nobar; /* lockstep (list / all): modules with strided loops of neither shape, modules whose
                                                    rewritten loops got no control barrier (each logged, rate-limited) */
    unsigned long lock_auto_modules, lock_auto_rejected; /* the automatic lockstep: modules rewritten, loops of the shape that failed the proof */
    int lock_auto;                         /* VKBRIDGE_SHARED_BARRIER_LOCKSTEP=auto (off unless asked for; t87): the
                                              strided loops that pass the past-the-end proof of any compute module, then level 2 for that module */
    unsigned long shm_filtered;            /* modules shm_barrier would have changed, left by those lists */
    int subst;                             /* VKBRIDGE_SPIRV_SUBST=1: <cache dir>/spv-subst/<app hash>.spv used in place of a module */
    int nmsenc;                            /* No Man's Sky's BC encoders unrolled, same output (server_nmsenc.c; VKBRIDGE_NMSENC) */
    unsigned dev_id;
    unsigned long subst_n;
    struct vkb_lowva *lowva;               /* VKBRIDGE_RE8VA=count|guard: near-zero raw-address writes counted (server_lowva.h); NULL: off */
    int re4cull;                           /* VKBRIDGE_RE4_CULL_ALL=1|2 (DIAG, spirv_re4cull.h): RE4's GPU culling chain undone in steps */
    uint64_t re4cull_cs[8], re4cull_fs[8]; /* the app hashes it takes (VKBRIDGE_RE4_CULL_CS / _FS, else the built-in lists) */
    unsigned re4cull_ncs, re4cull_nfs;
    unsigned long re4cull_done, re4cull_left; /* listed modules changed / listed modules left (why logged) */
} vkb_spvfix;

static vkb_spvfix *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t ? t->spvfix : NULL;
}

/* Patches one module in place; returns the number of composites changed. */
static unsigned fix_module(uint32_t *w, size_t bytes)
{
    size_t n = bytes / 4;
    if (n < 5 || w[0] != 0x07230203u) return 0;
    uint32_t bound = w[3];
    if (!bound || bound > (1u << 24)) return 0;
    uint8_t *spec = calloc(bound, 1);
    if (!spec) return 0;
    unsigned changed = 0;
    for (size_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) break;
        if (op == OP_FUNCTION) break; /* constants all come before the first function */
        if ((op == OP_SPEC_CONSTANT_TRUE || op == OP_SPEC_CONSTANT_FALSE || op == OP_SPEC_CONSTANT ||
             op == OP_SPEC_CONSTANT_COMPOSITE || op == OP_SPEC_CONSTANT_OP) && len >= 3 && w[i + 2] < bound) {
            spec[w[i + 2]] = 1;
        } else if (op == OP_CONSTANT_COMPOSITE && len >= 3 && w[i + 2] < bound) {
            int any = 0;
            for (uint32_t k = 3; k < len; k++) any |= w[i + k] < bound && spec[w[i + k]];
            if (any) {
                /* A composite of spec constants is itself one: declared so, it is no longer folded. */
                w[i] = (len << 16) | OP_SPEC_CONSTANT_COMPOSITE;
                spec[w[i + 2]] = 1;
                changed++;
            }
        }
        i += len;
    }
    free(spec);
    return changed;
}

static void note(vkb_spvfix *f, unsigned changed)
{
    if (!changed) return;
    unsigned long before = __atomic_fetch_add(&f->patched, changed, __ATOMIC_RELAXED);
    if (!before) VKB_INFO("SPIR-V fix: spec-constant composites redeclared for Mali's compiler (first in this device)");
}

static void fix_stages(vkb_spvfix *f, uint32_t n, const VkPipelineShaderStageCreateInfo *st)
{
    for (uint32_t i = 0; i < n; i++)
        for (const VkBaseInStructure *b = st[i].pNext; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
                const VkShaderModuleCreateInfo *mi = (const void *)b;
                note(f, fix_module((uint32_t *)mi->pCode, mi->codeSize));
            }
}

/* A stage's short name in a dump's file name */
static const char *stage_tag(VkShaderStageFlagBits st)
{
    switch (st) {
    case VK_SHADER_STAGE_VERTEX_BIT: return "vs";
    case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: return "tcs";
    case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: return "tes";
    case VK_SHADER_STAGE_GEOMETRY_BIT: return "gs";
    case VK_SHADER_STAGE_FRAGMENT_BIT: return "fs";
    case VK_SHADER_STAGE_COMPUTE_BIT: return "cs";
    default: return "stage";
    }
}

static int write_file(const char *path, const uint32_t *code, size_t size)
{
    FILE *o = fopen(path, "wb");
    if (!o) return 0;
    int ok = fwrite(code, 1, size, o) == size;
    return fclose(o) == 0 && ok;
}

/* failed-<process>-<pid>-d<device>-<n>-<stage>.spv in the pipeline cache directory (pulled with
 * run-as), and a copy in the session folder's failed-spv/ (the server log's directory: Send logs
 * and Share logs zip that folder, so the shaders come with the logs). Named per process and
 * device: one counter per device used to make Xwayland's dumps overwrite the ones Steam's update
 * window had made seconds before (issue #11). 16 per device, as before; the cache directory keeps
 * the newest DUMPS_KEPT of them over sessions. */
#define DUMPS_KEPT 64
static void prune_dumps(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dump {
        char name[256];
        time_t t;
    } *all = NULL;
    size_t n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (strncmp(e->d_name, "failed-", 7) || l < 11 || strcmp(e->d_name + l - 4, ".spv") || l >= 256) continue;
        char p[1000];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (n == cap) {
            struct dump *m = realloc(all, (cap = cap ? cap * 2 : 64) * sizeof(*all));
            if (!m) break;
            all = m;
        }
        snprintf(all[n].name, sizeof(all[n].name), "%s", e->d_name);
        all[n++].t = st.st_mtime;
    }
    closedir(d);
    while (n > DUMPS_KEPT) { /* the oldest out, one at a time (a few files) */
        size_t old = 0;
        for (size_t i = 1; i < n; i++)
            if (all[i].t < all[old].t) old = i;
        char p[1000];
        snprintf(p, sizeof(p), "%s/%s", dir, all[old].name);
        unlink(p);
        all[old] = all[--n];
    }
    free(all);
}

static void dump_code(vkb_spvfix *f, const uint32_t *code, size_t size, const char *why, const char *tag)
{
    const char *dir = vkb_pcache_dir();
    if (!dir) return;
    pthread_mutex_lock(&dump_lock);
    if (f->dumped >= 16) {
        pthread_mutex_unlock(&dump_lock);
        return;
    }
    unsigned nth = f->dumped++;
    const vkb_srv_table *t = vkb_srv_current_table();
    const vkb_srv_proc *pr = t ? t->proc : vkb_srv_current_proc();
    char who[40] = "";
    for (const char *c = pr && pr->comm[0] ? pr->comm : "server"; *c && strlen(who) < 31; c++) {
        size_t l = strlen(who);
        who[l] = (*c == '/' || *c == ' ' || *c == '.' || (unsigned char)*c < 32) ? '_' : *c;
        who[l + 1] = 0;
    }
    char name[160];
    snprintf(name, sizeof(name), "failed-%s-%d-d%u-%u-%s.spv", who, pr ? pr->pid : 0, t ? t->id : 0, nth, tag);
    char path[700];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (nth == 0) prune_dumps(dir);
    int ok = write_file(path, code, size);
    if (!ok && errno == ENOENT && vkb_cache_dir_ensure()) ok = write_file(path, code, size); /* the cache directory was removed */
    char sdir[620], spath[800];
    int copied = 0;
    if (vkb_report_dir(sdir, sizeof(sdir)) && *sdir) {
        snprintf(spath, sizeof(spath), "%s/failed-spv", sdir);
        mkdir(spath, 0700);
        snprintf(spath, sizeof(spath), "%s/failed-spv/%s", sdir, name);
        copied = write_file(spath, code, size);
    }
    pthread_mutex_unlock(&dump_lock);
    if (ok || copied) VKB_ERR("%s: shader saved to %s%s", why, ok ? path : spath, ok && copied ? " (and to the session folder's failed-spv/)" : "");
}

/* The per-vertex block rewrite of one module's code; NULL when it is not needed (or not possible). */
static uint32_t *wrap_pervertex(const uint32_t *code, size_t size, size_t *out_size)
{
    uint32_t *out = NULL;
    const char *why = NULL;
    if (vkb_spv_wrap_pervertex(code, size, &out, out_size, &why)) {
        static int told;
        if (!__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED))
            VKB_INFO("SPIR-V fix: per-vertex built-ins of geometry/tessellation shaders folded into gl_PerVertex blocks");
        return out;
    }
    if (why) VKB_WARN("SPIR-V fix: a geometry/tessellation shader kept its loose built-ins (%s); Mali may crash on it", why);
    return NULL;
}

/* A module's app hash in a comma-separated list of hashes, each the whole 16 hex digits or its
 * first ones (at least 4) */
static int hash_listed(const char *list, uint64_t h)
{
    char hex[17];
    snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);
    for (const char *p = list; p && *p;) {
        while (*p == ',' || *p == ' ') p++;
        size_t n = strcspn(p, ", ");
        if (n >= 4 && n <= 16 && !strncasecmp(p, hex, n)) return 1;
        p += n;
    }
    return 0;
}

/* VKBRIDGE_SPIRV_SUBST=1 (a debugging switch): a module whose app hash names a file in <pipeline
 * cache dir>/spv-subst/ (<16 hex digits>.spv, pushed there with run-as) gets that file's code in
 * its place, before the other rewrites; for trying a changed shader without a new build. NULL
 * when there is none (or it is not SPIR-V). */
static uint32_t *subst_code(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    const char *dir = vkb_pcache_dir();
    if (!f->subst || !dir) return NULL;
    uint64_t h = vkb_spv_app_hash(code, size);
    char path[700];
    snprintf(path, sizeof(path), "%s/spv-subst/%016llx.spv", dir, (unsigned long long)h);
    FILE *in = fopen(path, "rb");
    if (!in) return NULL;
    uint32_t *out = NULL;
    long n = fseek(in, 0, SEEK_END) == 0 ? ftell(in) : -1;
    if (n >= 20 && n < (64l << 20) && !(n & 3) && fseek(in, 0, SEEK_SET) == 0 && (out = malloc((size_t)n)) &&
        fread(out, 1, (size_t)n, in) == (size_t)n && out[0] == 0x07230203u) {
        *out_size = (size_t)n;
        __atomic_add_fetch(&f->subst_n, 1, __ATOMIC_RELAXED);
        VKB_INFO("SPIR-V subst: module %016llx (%zu bytes) replaced by spv-subst/%016llx.spv (%ld bytes)", (unsigned long long)h, size,
                 (unsigned long long)h, n);
    } else {
        VKB_WARN("SPIR-V subst: %s is not a SPIR-V module; not used", path);
        free(out);
        out = NULL;
    }
    fclose(in);
    return out;
}

/* The wg_init rewrite of one module's code; NULL when nothing changes. Arm's drivers make the
 * zero initializers DXVK puts on compute shaders' shared memory very slow (spirv_wginit.c). */
static uint32_t *wg_init(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->wginit) return NULL;
    uint32_t *out = NULL;
    vkb_wginit_stats st;
    const char *why = NULL;
    int r = vkb_spv_wg_init(code, size, &out, out_size, &st, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: wg_init: a module's workgroup initializers left as they are (%s)%s", why,
                 f->wgzero ? "; wg_zero takes it" : "");
        return NULL;
    }
    if (r == 0) return NULL;
    if (!__atomic_fetch_add(&f->wginit_modules, 1, __ATOMIC_RELAXED))
        VKB_INFO("SPIR-V fix: wg_init: workgroup memory zeroed by the shader instead of initializers (first module: %u variable(s), %u array(s))",
                 st.vars, st.arrays);
    return out;
}

/* The wls_guard rewrite of one module's code (spirv_wlsguard.h); NULL when nothing changes (or audit). One line per module
 * (by the app's hash, once), at most 256 modules a device; then only the totals at device destruction. */
static uint32_t *wls_guard(vkb_spvfix *f, const uint32_t *code, size_t size, uint64_t app_hash, size_t *out_size)
{
    if (!f->wlsguard) return NULL;
    uint32_t *out = NULL;
    vkb_wlsguard_stats st;
    const char *why = NULL;
    int r = vkb_spv_wls_guard(code, size, f->wlsguard == 2 ? VKB_WLS_AUDIT : 0, f->shared_limit, &out, out_size, &st, &why);
    if (r == 0 && !st.total) return NULL;
    int first = 0;
    pthread_mutex_lock(&f->lock);
    uint64_t h = app_hash ? app_hash : 1;
    for (unsigned k = 0, i = (unsigned)h & 255; k < 256; k++, i = (i + 1) & 255) {
        if (f->wls_seen[i] == h) break;
        if (!f->wls_seen[i]) {
            f->wls_seen[i] = h, first = 1;
            break;
        }
    }
    if (first) {
        if (r < 0) f->wls_left++;
        else {
            f->wls_bounded += st.bounded, f->wls_skipped += st.skipped, f->wls_padded += st.vars_padded;
            if (st.umins) f->wls_modules++;
        }
    }
    pthread_mutex_unlock(&f->lock);
    if (first && r < 0) {
        VKB_INFO("SPIR-V fix: wls_guard: %016llx: left as it is (%s)", (unsigned long long)app_hash, why ? why : "?");
    } else if (first) {
        char l[512];
        vkb_wlsguard_line(&st, l, sizeof(l));
        VKB_INFO("SPIR-V fix: wls_guard: %016llx: %s%s", (unsigned long long)app_hash, l, f->wlsguard == 2 ? " (audit: not changed)" : "");
    }
    return r == 1 ? out : NULL;
}

/* The inlining of functions that take a descriptor (spirv_inline.h); NULL when nothing changes. */
static uint32_t *desc_inline(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->inl) return NULL;
    uint32_t *out = NULL;
    unsigned calls = 0, funcs = 0;
    const char *why = NULL;
    int r = vkb_spv_inline(code, size, &out, out_size, &calls, &funcs, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: inline: a module left as it is (%s)", why);
        return NULL;
    }
    if (r == 0) return NULL;
    unsigned long n = __atomic_add_fetch(&f->inl_modules, 1, __ATOMIC_RELAXED);
    unsigned long u = __atomic_add_fetch(&f->inl_calls, calls, __ATOMIC_RELAXED);
    if (n <= 4 || !(n & (n - 1)))
        VKB_INFO("SPIR-V fix: inline: functions that take a descriptor (a sampler or image) inlined (Huawei's compiler crashes on a descriptor "
                 "picked by a runtime index and passed into one): module %lu (app %016llx), %u call(s), %u function(s) dropped; %lu call(s) so far",
                 n, (unsigned long long)vkb_spv_app_hash(code, size), calls, funcs, u);
    return out;
}

/* The primid rewrite of one module's code (spirv_primid.h); NULL when nothing changes. */
static uint32_t *prim_id(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->primid) return NULL;
    uint32_t *out = NULL;
    unsigned dropped = 0;
    const char *why = NULL;
    int r = vkb_spv_primid(code, size, &out, out_size, &dropped, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: primid: a module left as it is (%s)", why);
        return NULL;
    }
    if (r == 0) return NULL;
    unsigned long n = __atomic_add_fetch(&f->pid_modules, 1, __ATOMIC_RELAXED);
    if (n <= 4 || !(n & (n - 1)))
        VKB_INFO("SPIR-V fix: primid: duplicate PrimitiveId inputs made one (zink's provoking-vertex geometry shader; Huawei's driver refuses "
                 "the pipeline otherwise): module %lu (app %016llx), %u dropped", n, (unsigned long long)vkb_spv_app_hash(code, size), dropped);
    return out;
}

/* The unpack_half rewrite (spirv_unpackhalf.h); NULL when nothing changes. */
static uint32_t *unpack_half(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size, unsigned flags)
{
    uint32_t *out = NULL;
    unsigned n = 0;
    if (vkb_spv_unpack_half(code, size, flags, &out, &n) != 1) return NULL;
    *out_size = size;
    if (!flags) {
        unsigned long k = __atomic_add_fetch(&f->uhalf_modules, 1, __ATOMIC_RELAXED);
        if (k <= 16 || !(k & (k - 1)))
            VKB_INFO("SPIR-V fix: unpack_half: module %lu (app %016llx): %u unpack(s) of a masked low half without the mask", k,
                     (unsigned long long)vkb_spv_app_hash(code, size), n);
    }
    return out;
}

/* w3_selarr: The Witcher 3 (DX12, vkd3d-proton) outdoor terrain fragment shaders (the 4-RT terrain pass: 4.6-8.2 ms of ~42 ms per frame at
 * White Orchard on a Mali-G925). Of spirv_selarr.c's two parts only derivneg runs here: a derivative of a negated value becomes the negated
 * derivative and a repeated one a copy, where the value reaches only sample gradients (fewer values live across the shader's loop). Timed on
 * the tablets' own compilers (the exact module alone, 1024x1024, 12 runs each): -8.2 % on a Mali-G925 r49p1, -8.4 % on a G720 r44p1; its
 * alpha-tested twin came out +19.6 % on the G925, so it is not listed. The array selects (malioc
 * r56p1: load/store 170 -> 80) made the G925 slower (+29 %; the terrain pass 4.7 -> 5.7 ms in the game), so they stay off
 * (VKBRIDGE_W3_SELARR_ARRAYS=1, host tests only). Only these modules: named by the game's own code (vkb_spv_app_hash, the dump-spirv h- name),
 * the code that reaches this pass must be the bytes the rewrite was proven on (FNV-1a), and the result must be the proven module: the same
 * render targets as the original bit for bit on lavapipe and on the Mali-G720 and G925 (64 / 16 input sets, 2 runs per tablet). Anything else (another game
 * build, another rewrite of ours ahead of this one) keeps the module as it is, logged once per module.
 * Test switch (host): VKBRIDGE_W3_SELARR_EXTRA=<app hash>:<in hash>:<out hash>[,...] adds modules (out hash 0: any result). */
typedef struct {
    uint64_t app, in, out;
} w3sel_mod;
#define W3SEL_EXTRA 4
static w3sel_mod w3sel_tab[1 + W3SEL_EXTRA] = {
    {0xcdb7e65cab65e383ull, 0xbb8775ce7e1945c9ull, 0xe2816a80278ced90ull}, /* terrain, 4 RTs: -8.2 % G925, -8.4 % G720 */
    /* not h-a8954bcdd073dee4 (the same with an alpha test): bit-exact too, but +19.6 % on the G925 (-1.5 % G720) */
};
static unsigned w3sel_n = 1;
static pthread_once_t w3sel_once = PTHREAD_ONCE_INIT;
static void w3sel_extra(void)
{
    const char *e = vkb_srv_env("VKBRIDGE_W3_SELARR_EXTRA");
    while (e && *e && w3sel_n < 1 + W3SEL_EXTRA) {
        unsigned long long a, i, o;
        int n = 0;
        if (sscanf(e, "%llx:%llx:%llx%n", &a, &i, &o, &n) != 3) break;
        w3sel_tab[w3sel_n++] = (w3sel_mod){a, i, o};
        e += n;
        if (*e == ',') e++;
    }
}

/* app = the app's own code (its hash names the module); code = what the rewrites before this one made of it */
static uint32_t *w3_selarr(vkb_spvfix *f, const uint32_t *app, size_t app_size, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->w3sel) return NULL;
    pthread_once(&w3sel_once, w3sel_extra);
    uint64_t ah = vkb_spv_app_hash(app, app_size);
    const w3sel_mod *t = NULL;
    for (unsigned i = 0; i < w3sel_n; i++)
        if (w3sel_tab[i].app == ah) t = &w3sel_tab[i];
    if (!t) return NULL;
    uint64_t ih = vkb_spv_code_hash(code, size);
    const char *why = NULL;
    uint32_t *out = NULL;
    size_t os = 0;
    vkb_selarr_stats st;
    uint64_t oh = 0;
    if (ih != t->in) why = "the code reaching it is not the code it was proven on (another rewrite ahead of it, or another build)";
    else if (vkb_spv_selarr(code, size, f->w3sel_parts, &out, &os, &st) != 1) why = "nothing rewritten";
    else if (t->out && (oh = vkb_spv_code_hash(out, os)) != t->out) why = "the result is not the proven module";
    if (why) {
        free(out);
        if (__atomic_add_fetch(&f->w3sel_told, 1, __ATOMIC_RELAXED) <= 16)
            VKB_WARN("SPIR-V fix: w3_selarr: module h-%016llx kept as it is: %s (in %016llx, out %016llx)", (unsigned long long)ah, why,
                     (unsigned long long)ih, (unsigned long long)oh);
        return NULL;
    }
    unsigned long k = __atomic_add_fetch(&f->w3sel_modules, 1, __ATOMIC_RELAXED);
    VKB_INFO("SPIR-V fix: w3_selarr: module h-%016llx (%lu): %u array(s) in registers (%u load(s), %u select(s)), %u derivative(s) negated, "
             "%u reused; %zu -> %zu bytes", (unsigned long long)ah, k, st.arrays, st.loads, st.selects, st.neg, st.dup, size, os);
    *out_size = os;
    return out;
}

/* spill_remat (spirv_spillremat.h): long-lived values built from read-only memory made again next to far uses, ONLY on listed modules
 * that were timed alone on the tablets' own compilers (the exact module, 1024x1024, interleaved runs) and gave the original's outputs
 * bit for bit there (8 input sets x 3 runs, fullscreen fragment shaders drawn as one triangle) and on lavapipe. On shaders that spill
 * little the same rewrite is SLOWER (+7..+16 % on a Mali-G720), so nothing is rewritten by shape. A row runs only when it is
 * 'confirmed' (faster and exact on BOTH a Mali-G720 r44p1 and a G925 r49p1); VKBRIDGE_SPILLREMAT_UNCONFIRMED=1 runs the others too
 * (test builds). Keyed like w3_selarr: the game's name for the module (vkb_spv_app_hash), the exact bytes reaching the pass (FNV-1a;
 * another rewrite of ours ahead of it, another vkd3d-proton build or another layout keeps the module) and the result's hash.
 * Every module listed but left as it is says why, once. Test switch (host): VKBRIDGE_SPILLREMAT_EXTRA=<app>:<in>:<out>[:u][,...]
 * (out 0: any result; ':u' = a row not confirmed yet). */
typedef struct {
    uint64_t app, in, out;
    int confirmed;
} sprm_mod;
#define SPRM_EXTRA 4
static sprm_mod sprm_tab[7 + SPRM_EXTRA] = {
    /* Cyberpunk 2077 (vkd3d-proton texel-buffer path: every Mali but the G925, which runs it with Performance Plus = other bytes),
     * deferred-lighting fullscreen fragment shaders, 7.9 % of CP's GPU time at a street spot (3962): Mali-G720 r44p1 */
    {0x396246a7ed87487dull, 0xbe84499f982245afull, 0xc5b400a024dd95daull, 1}, /* -14.1 % G720, -5..-7 % G925 r49p1 (DEV5, the bridge's own bytes) */
    {0xd2b7256547c820e9ull, 0x043faa79947ef427ull, 0x527107fac9d4caa3ull, 1}, /* -18.4 % G720, -5..-8 % G925 */
    {0x496473cdbeb44779ull, 0x07bdde75dc47c0c3ull, 0x8582217eb5b630e4ull, 1}, /* -14.0 % G720, -15..-18 % G925 */
    {0x3390e60b679e2a97ull, 0x9ef5acdee85c8b91ull, 0x292e2311f235e76bull, 0}, /* -7.4 % G720 but +1..+4 % G925 r49p1 (DEV5): NOT confirmed (one-off zero on the G720 once, not repeated) */
    {0x8413406689153575ull, 0x8f396be15d0bc8e3ull, 0xa841919ccf690e90ull, 1}, /* -6.4 % G720, -7 % G925 */
    {0xc24de11bddc6b5ebull, 0x0c9b6a0c28580ec5ull, 0x6f55d1dce71627e9ull, 1}, /* -5.8 % G720, -8..-20 % G925 (noisy) */
    /* The Witcher 3: tiled-lighting compute shader (16x16, ~7 % of W3's GPU time) */
    {0xe3faef65c8dff668ull, 0x9078ce0f4aed37b9ull, 0x5382adf4a4ef9f1full, 1}, /* -19.2 % G720, -5..-7 % G925 (DEV5 bridge bytes -2..-6, DEV2 timed -5.0 min / -6.6 low-4 median) */
    /* not: Cyberpunk 62b3265358b45736 (+15.6 % G720), 8068486a17991bb3 (+3.6 %), 28fd775be03ea149 (flat); The Witcher 3
     * 6b03960157fc50ba (+10.2 %); Cyberpunk compute 6e2b934d8d350d3f (+7.1 %) */
};
static unsigned sprm_n = 7;
static pthread_once_t sprm_once = PTHREAD_ONCE_INIT;
static void sprm_extra(void)
{
    const char *e = vkb_srv_env("VKBRIDGE_SPILLREMAT_EXTRA");
    while (e && *e && sprm_n < 7 + SPRM_EXTRA) {
        unsigned long long a, i, o;
        int n = 0;
        if (sscanf(e, "%llx:%llx:%llx%n", &a, &i, &o, &n) != 3) break;
        e += n;
        int conf = 1;
        if (!strncmp(e, ":u", 2)) conf = 0, e += 2; /* a row not confirmed yet */
        sprm_tab[sprm_n++] = (sprm_mod){a, i, o, conf};
        if (*e == ',') e++;
    }
}

static uint32_t *spill_remat(vkb_spvfix *f, const uint32_t *app, size_t app_size, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->sprm) return NULL;
    pthread_once(&sprm_once, sprm_extra);
    uint64_t ah = vkb_spv_app_hash(app, app_size);
    const sprm_mod *t = NULL;
    for (unsigned i = 0; i < sprm_n; i++)
        if (sprm_tab[i].app == ah) t = &sprm_tab[i];
    if (!t) return NULL;
    uint64_t ih = vkb_spv_code_hash(code, size), oh = 0;
    const char *why = NULL, *pwhy = NULL;
    uint32_t *out = NULL;
    size_t os = 0;
    vkb_spillremat_stats st;
    int r = 0;
    if (!t->confirmed && !f->sprm_unconfirmed) why = "not confirmed on both tablets yet (VKBRIDGE_SPILLREMAT_UNCONFIRMED=1 runs it)";
    else if (ih != t->in) why = "the code reaching it is not the code it was proven on (another rewrite ahead of it, or another build)";
    else if ((r = vkb_spv_spillremat(code, size, 800, &out, &os, &st, &pwhy)) != 1) why = r < 0 ? pwhy : "nothing rewritten";
    else if (t->out && (oh = vkb_spv_code_hash(out, os)) != t->out) why = "the result is not the proven module";
    if (why) {
        free(out);
        if (__atomic_add_fetch(&f->sprm_told, 1, __ATOMIC_RELAXED) <= 16)
            VKB_WARN("SPIR-V fix: spill_remat: module h-%016llx kept as it is: %s (in %016llx, out %016llx)", (unsigned long long)ah,
                     why ? why : "?", (unsigned long long)ih, (unsigned long long)oh);
        return NULL;
    }
    unsigned long k = __atomic_add_fetch(&f->sprm_modules, 1, __ATOMIC_RELAXED);
    VKB_INFO("SPIR-V fix: spill_remat: module h-%016llx (%lu): %u value(s) made again for %u far use(s) at %u place(s), %u instruction(s) "
             "added; %zu -> %zu bytes%s", (unsigned long long)ah, k, st.values, st.uses, st.points, st.added, size, os,
             t->confirmed ? "" : " (unconfirmed row)");
    *out_size = os;
    return out;
}

/* The heap_clamp (H1) rewrite of one module's code; NULL when nothing changes. */
static uint32_t *heap_clamp(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->hclamp) return NULL;
    uint32_t mx[11];
    for (int i = 0; i < 11; i++) mx[i] = __atomic_load_n(&f->hc_max[i], __ATOMIC_RELAXED);
    uint32_t *out = NULL;
    vkb_heapclamp_stats st;
    const char *why = NULL;
    int r = vkb_spv_heap_clamp(code, size, mx, &out, out_size, &st, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "heap clamp: a module left as it is (%s)", why);
        return NULL;
    }
    __atomic_add_fetch(&f->hc_left, st.left, __ATOMIC_RELAXED);
    if (r == 0) return NULL;
    unsigned long n = __atomic_add_fetch(&f->hc_modules, 1, __ATOMIC_RELAXED);
    unsigned long c = __atomic_add_fetch(&f->hc_clamped, st.clamped, __ATOMIC_RELAXED);
    if (n <= 8 || !(n & (n - 1)))
        VKB_INFO("heap clamp: module %lu (app %016llx), %u indices clamped, %u left (no known maximum or not 32-bit); %lu indices so far "
                 "(maxima: sampled %u, storage image %u, storage buffer %u, uniform buffer %u, sampler %u)", n,
                 (unsigned long long)vkb_spv_app_hash(code, size), st.clamped, st.left, c, mx[2], mx[3], mx[7], mx[6], mx[0]);
    return out;
}

/* the module's first entry point's execution model (5 = GLCompute); -1: none found */
static int spv_first_model(const uint32_t *code, size_t size)
{
    size_t n = size / 4;
    if (n < 5 || code[0] != 0x07230203u) return -1;
    for (size_t i = 5; i < n;) {
        uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
        if (!len || i + len > n) return -1;
        if (op == 15 && len >= 3) return (int)code[i + 1];
        if (op == 54) return -1; /* the first function: entry points come before it */
        i += len;
    }
    return -1;
}

/* The robust_image rewrite of one module's code; NULL when nothing changes. */
static uint32_t *robust_image(vkb_spvfix *f, const uint32_t *code, size_t size, const uint32_t *app, size_t app_size, size_t *out_size)
{
    if (!f->rimage) return NULL;
    if (f->rimage == 2 || f->rimage == 3) {
        int em = spv_first_model(code, size);
        if ((f->rimage == 2) != (em == 5)) {
            __atomic_add_fetch(&f->rimage_stage_skipped, 1, __ATOMIC_RELAXED);
            return NULL;
        }
    }
    uint32_t *out = NULL;
    vkb_robustimage_stats st;
    const char *why = NULL;
    int r = vkb_spv_robust_image(code, size, &out, out_size, &st, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "robust image: a module left as it is (%s)", why);
        return NULL;
    }
    __atomic_add_fetch(&f->rimage_left, st.left, __ATOMIC_RELAXED);
    if (r == 0) return NULL;
    unsigned long n = __atomic_add_fetch(&f->rimage_modules, 1, __ATOMIC_RELAXED);
    unsigned long l = __atomic_add_fetch(&f->rimage_reads, st.reads, __ATOMIC_RELAXED);
    if (n <= 8 || !(n & (n - 1)))
        VKB_INFO("robust image: module %lu (app %016llx), %u reads guarded, %u left, %u writes (left as they are); %lu reads so far", n,
                 (unsigned long long)vkb_spv_app_hash(app, app_size), st.reads, st.left, st.writes, l);
    return out;
}

/* The robust_ssbo rewrite of one module's code; NULL when nothing changes. */
static uint32_t *robust_ssbo(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->rssbo) return NULL;
    uint32_t *out = NULL;
    vkb_robustssbo_stats st;
    const char *why = NULL;
    int r = vkb_spv_robust_ssbo(code, size, &out, out_size, &st, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "robust ssbo: a module left as it is (%s)", why);
        return NULL;
    }
    __atomic_add_fetch(&f->rssbo_stores, st.stores, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->rssbo_left, st.left_type + st.left_index, __ATOMIC_RELAXED);
    if (r == 0) return NULL;
    unsigned long n = __atomic_add_fetch(&f->rssbo_modules, 1, __ATOMIC_RELAXED);
    unsigned long l = __atomic_add_fetch(&f->rssbo_loads, st.loads, __ATOMIC_RELAXED);
    if (n <= 8 || !(n & (n - 1)))
        VKB_INFO("robust ssbo: module %lu (app %016llx), %u loads guarded, %u stores (left as they are), %u loads left (not a scalar/vector "
                 "or a 32-bit index); %lu loads so far", n, (unsigned long long)vkb_spv_app_hash(code, size), st.loads, st.stores,
                 st.left_type + st.left_index, l);
    return out;
}

/* LIVESAMPLES_ONLY (VKBRIDGE_SPV_LIVE_SAMPLES_ONLY, with VKBRIDGE_SPV_LIVE_SAMPLES=1; unset: every module as before): the pass
 * only on the listed modules. "re4" = Resident Evil 4's fault group: the 58 fragment shaders of the 42 graphics pipelines that faulted
 * as a group in the live bisect (Mali-G925 r49p1) + the faulting shader of a test run
 * (b6ef = f9a8cfef6a63d6fc). Any other value: app hashes, "h-" optional, separated by commas / spaces. Why: on the other ~270
 * modules the pass makes helper pixels read 0, so a derivative of the read is wrong on triangle edges (a shimmering rim on
 * thin geometry = the foliage flicker / triangle outlines, not shown). Keyed by the game's code (another vkd3d-proton build =
 * other names: the list then matches nothing and the device line says how many it took). */
static const uint64_t ls_re4[] = {
    0x07636013ea133733ull, 0x0d15f85f2b5450ddull, 0x0fbd5b11882f105cull, 0x0ff044c896059d54ull,
    0x14c30042480597d1ull, 0x16a9b4421b822c99ull, 0x194996d2183ca54cull, 0x1b0659610cc0d60dull,
    0x1c278a15cc95d1cbull, 0x2187cf2343fa3330ull, 0x2b166f47eec76addull, 0x2ddc83c2fa6aa5ccull,
    0x317b42012b5a0e13ull, 0x371259f83fac971bull, 0x3a907aebac2655b4ull, 0x3ce57dbed60195bbull,
    0x4367cd3b0b9eee50ull, 0x48ed28e2bea6898aull, 0x4cb541e661fcfb1full, 0x4dffb66af633fee9ull,
    0x4ed791f2362c8c57ull, 0x50f943ea93afcf37ull, 0x5168bcf208cba4edull, 0x51915e72a8db1ec3ull,
    0x5af564d564545f4bull, 0x5bccd863b1cb6edcull, 0x5fee600e101f6046ull, 0x61c2a6684068f72aull,
    0x6df89089897cd74bull, 0x6eb3ccb7138ab278ull, 0x73c720ebd9091240ull, 0x74079a6a4f50af26ull,
    0x74f642a8ce76ec93ull, 0x74f8df451c7441ccull, 0x75a2244c00272000ull, 0x806dd3f55be31131ull,
    0x80d952097f79c5b8ull, 0x8d7915631bb2a043ull, 0x8f9f8425568c3bc3ull, 0x9034a949d23bd82cull,
    0x93d554635a8f53f5ull, 0x982245130bf4482dull, 0x99230ea0eca11b59ull, 0x9aaa22e1dd75c63full,
    0x9b99e5e82c12daf7ull, 0xa96f83e485df2a6cull, 0xc34712e3a88f9a73ull, 0xca13a01c0737b4c6ull,
    0xcacc55f61d4bbf5bull, 0xd35dc3ac20470e1full, 0xd5f7c9b086577b44ull, 0xdae4f1393b492fd0ull,
    0xde5c2ffb09202fe5ull, 0xdf25266420a9649eull, 0xe1b18668dcf42887ull, 0xe90f34703e6d76deull,
    0xef053c7d9f65c5bbull, 0xf662a77eacee21b4ull, 0xf9a8cfef6a63d6fcull,
};
#define LS_ONLY_MAX 512
static uint64_t ls_only_tab[LS_ONLY_MAX];

static int ls_listed(const vkb_spvfix *f, uint64_t ah)
{
    for (unsigned i = 0; i < f->ls_only_n; i++)
        if (f->ls_only[i] == ah) return 1;
    return 0;
}

/* The live_samples rewrite of one module's code; NULL when nothing changes. ah: the game's name for the module */
static uint32_t *live_samples(vkb_spvfix *f, const uint32_t *code, size_t size, uint64_t ah, size_t *out_size)
{
    if (!f->livesamples) return NULL;
    if (f->ls_only && !ls_listed(f, ah)) {
        __atomic_add_fetch(&f->ls_skipped, 1, __ATOMIC_RELAXED);
        return NULL;
    }
    uint32_t *out = NULL;
    unsigned reads = 0, left = 0;
    const char *why = NULL;
    int r = vkb_spv_live_samples(code, size, &out, out_size, &reads, &left, &why);
    if (r < 0) VKB_ONCE(VKB_LOG_WARN, "live samples: a module left as it is (%s)", why);
    if (r <= 0) return NULL;
    unsigned long n = __atomic_add_fetch(&f->ls_modules, 1, __ATOMIC_RELAXED), l = __atomic_add_fetch(&f->ls_reads, reads, __ATOMIC_RELAXED);
    if (n <= 8 || !(n & (n - 1)))
        VKB_INFO("live samples: module %lu (app %016llx), %u reads of data-driven textures on live pixels only, %u left; %lu reads so far", n,
                 (unsigned long long)vkb_spv_app_hash(code, size), reads, left, l);
    return out;
}

/* The remat rewrite of one module's code; NULL when nothing changes. */
static uint32_t *remat(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->remat) return NULL;
    uint32_t *out = NULL;
    unsigned uses = 0;
    const char *why = NULL;
    int r = vkb_spv_remat(code, size, &out, out_size, &uses, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: remat: a module left as it is (%s)", why);
        return NULL;
    }
    if (r == 0) return NULL;
    unsigned long n = __atomic_add_fetch(&f->remat_modules, 1, __ATOMIC_RELAXED);
    unsigned long u = __atomic_add_fetch(&f->remat_uses, uses, __ATOMIC_RELAXED);
    if (n <= 4 || !(n & (n - 1)))
        VKB_INFO("SPIR-V fix: remat: descriptors loaded in a loop re-made where the loop is left (Mali's compiler faults on them): "
                 "module %lu (app %016llx), %u use(s); %lu so far",
                 n, (unsigned long long)vkb_spv_app_hash(code, size), uses, u);
    return out;
}

/* The tesslevel rewrite of one module's code; NULL when nothing changes. */
static uint32_t *tess_level(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->tesslvl) return NULL;
    uint32_t *out = NULL;
    unsigned loads = 0;
    const char *why = NULL;
    int r = vkb_spv_tesslevel(code, size, &out, out_size, &loads, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: tess_level_copy: a tessellation control shader left as it is (%s); Mali may crash on it", why);
        return NULL;
    }
    if (r == 0) return NULL;
    unsigned long n = __atomic_add_fetch(&f->tl_modules, 1, __ATOMIC_RELAXED);
    unsigned long l = __atomic_add_fetch(&f->tl_loads, loads, __ATOMIC_RELAXED);
    if (n <= 4 || !(n & (n - 1)))
        VKB_INFO("SPIR-V fix: tess_level_copy: a tessellation control shader's read-back of its tess levels made from a private copy "
                 "(Mali's compiler faults on it): module %lu (app %016llx), %u load(s); %lu so far",
                 n, (unsigned long long)vkb_spv_app_hash(code, size), loads, l);
    return out;
}

/* The wg_zero rewrite of one module's code; NULL when nothing changes. */
static uint32_t *wg_zero(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->wgzero) return NULL;
    uint32_t *out = NULL;
    unsigned vars = 0;
    const char *why = NULL;
    int r = vkb_spv_wg_zero(code, size, &out, out_size, &vars, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: wg_zero: a module left as it is (%s)", why);
        return NULL;
    }
    if (r == 0) return NULL;
    unsigned long before = __atomic_fetch_add(&f->wgz_modules, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->wgz_vars, vars, __ATOMIC_RELAXED);
    if (!before) VKB_INFO("SPIR-V fix: wg_zero: workgroup variable initializers done by one invocation (first module: %u)", vars);
    return out;
}

/* The shl_barrier rewrite of one module's code; NULL when nothing changes. */
static uint32_t *shl_barrier(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    if (!f->shl) return NULL;
    __atomic_add_fetch(&f->shl_seen, 1, __ATOMIC_RELAXED);
    uint32_t *out = NULL;
    vkb_shlbarrier_stats st;
    const char *why = NULL;
    int r = vkb_spv_shl_barrier(code, size, &out, out_size, &st, &why);
    if (r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: shl_barrier: a module left as it is (%s)", why);
        return NULL;
    }
    if (r == 0) return NULL;
    unsigned long before = __atomic_fetch_add(&f->shl_modules, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->shl_barriers, st.scalar + st.vector, __ATOMIC_RELAXED);
    if (!before)
        VKB_INFO("SPIR-V fix: shl_barrier: optimization barriers after constant left shifts (first module: %u scalar, %u vector)",
                 st.scalar, st.vector);
    return out;
}

/* VKBRIDGE_SHARED_BARRIER_DUMP=1: a compute module with shared memory, or (with wave32 on) with
 * subgroup operations, saved as the app gave it, for a look at its pattern (<pipeline cache
 * dir>/shm-spirv/<app hash>-<c>c<i>i<e>e<m>m<tags>.spv: the barriers shm_barrier put in (top
 * level, inside uniform constructs, at entries, memory); tags: -sg its subgroup operations may
 * count on a size, -ad they adapt to it, -bf only BroadcastFirst / Elect, -w32 wave32 emulated
 * it, -w32left it could not, -left shm_barrier could not; at most VKBRIDGE_SHARED_BARRIER_DUMP_MAX) */
static void save_shared(vkb_spvfix *f, const uint32_t *code, size_t size, int r, const vkb_shmbarrier_stats *st, int cls, int w32)
{
    const char *dir = vkb_pcache_dir();
    if (!dir || __atomic_fetch_add(&f->shm_saved, 1, __ATOMIC_RELAXED) >= f->dump_max) return;
    char path[700];
    snprintf(path, sizeof(path), "%s/shm-spirv", dir);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/shm-spirv/%016llx-%uc%ui%ue%um%s%s%s.spv", dir, (unsigned long long)vkb_spv_app_hash(code, size),
             r > 0 ? st->control : 0, r > 0 ? st->inside : 0, r > 0 ? st->entry : 0, r > 0 ? st->memory : 0,
             cls == VKB_SG_FIXED ? "-sg" : cls == VKB_SG_ADAPTS ? "-ad" : cls == VKB_SG_ANY_SIZE ? "-bf" : "",
             w32 > 0 ? "-w32" : w32 < 0 ? "-w32left" : "", r < 0 ? "-left" : "");
    FILE *o = fopen(path, "wb");
    if (!o) return;
    fwrite(code, 1, size, o);
    fclose(o);
}

/* The shm_barrier rewrite of one module's code; NULL when nothing changes. *r: the pass's
 * answer, *cls: the class of its subgroup operations when it has shared memory (else -1) */
static uint32_t *shm_barrier(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size, vkb_shmbarrier_stats *st, int *r,
                             int *cls)
{
    memset(st, 0, sizeof(*st));
    *r = 0, *cls = -1;
    if (!f->shm && !f->lock_auto) return NULL;
    __atomic_add_fetch(&f->shm_seen, 1, __ATOMIC_RELAXED);
    uint32_t *out = NULL, *lock = NULL;
    const char *why = NULL;
    const uint32_t *in = code;
    size_t in_size = size, lock_size = 0;
    unsigned nloops = 0;
    uint32_t bphis[VKB_LOCKSTEP_MAX];
    int level = f->shm, autolock = 0;
    unsigned shape_b = 0;
    if (f->shm_lockstep && (!strcmp(f->shm_lockstep, "all") || hash_listed(f->shm_lockstep, vkb_spv_app_hash(code, size)))) {
        /* named by a preset (or "all"): taken as right without the proof */
        const char *lwhy = NULL;
        unsigned left = 0;
        int lr = vkb_spv_lockstep_loops_ex(code, size, &lock, &lock_size, &nloops, &left, &lwhy);
        if (lr < 0) VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: shm_barrier: lockstep: a module's loops left as they are (%s)", lwhy);
        if (left) {
            unsigned long k = __atomic_add_fetch(&f->shm_lock_left, 1, __ATOMIC_RELAXED);
            if (k <= 16 || !(k & (k - 1)))
                VKB_INFO("SPIR-V fix: shm_barrier: lockstep: module %016llx: %u strided loop(s) with shared accesses left as they are "
                         "(neither DXVK's nor dxil-spirv's shape: exits, tests or n not as the rewrite needs); %lu such module(s) so far",
                         (unsigned long long)vkb_spv_app_hash(code, size), left, k);
        }
        if (lr > 0) {
            in = lock, in_size = lock_size;
            /* dxil-spirv's loop shape (RE Village c265/bb9c): their trip count is read-only data, level 3 sees it uniform; others as set */
            shape_b = nloops ? vkb_spv_lockstep_last_shape_b() : 0;
            if (shape_b && f->shm >= 2) level = 3;
        }
    } else if (f->lock_auto && !(f->shm_skip && hash_listed(f->shm_skip, vkb_spv_app_hash(code, size)))) {
        /* no list names it: only loops that pass the proof, and then level 2 for this module alone */
        const char *lwhy = NULL;
        unsigned rej = 0;
        int lr = vkb_spv_lockstep_auto(code, size, f->hw_subgroup, &lock, &lock_size, &nloops, bphis, &rej, &lwhy);
        if (rej) {
            __atomic_add_fetch(&f->lock_auto_rejected, rej, __ATOMIC_RELAXED);
            VKB_INFO("SPIR-V fix: lockstep auto: module %016llx: %u strided loop(s) of the shape left as they are (not proven safe)",
                     (unsigned long long)vkb_spv_app_hash(code, size), rej);
        }
        if (lr > 0) in = lock, in_size = lock_size, autolock = 1, level = 2;
        else if (lr < 0) VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: lockstep auto: a module's loops left as they are (%s)", lwhy);
    }
    if (!level) return NULL; /* neither shm_barrier nor a loop to fix */
    *r = vkb_spv_shm_barrier(in, in_size, level, &out, out_size, st, &why);
    if (autolock && *r > 0 && !vkb_spv_lockstep_barriers_ok(out, *out_size, bphis, nloops)) {
        /* the bound is not the same for the group (level 2 put no control barriers into the loop), or the barriers do not order its shared
         * accesses: the extra iterations could be seen, so the module stays as the app made it */
        VKB_INFO("SPIR-V fix: lockstep auto: module %016llx: loop(s) left as they are (no control barriers around their shared accesses)",
                 (unsigned long long)vkb_spv_app_hash(code, size));
        __atomic_add_fetch(&f->lock_auto_rejected, nloops, __ATOMIC_RELAXED);
        free(out);
        out = NULL;
        *r = 0;
    }
    if (autolock && *r <= 0) {
        /* the loops alone fix nothing: the module stays as the app made it */
        free(lock);
        lock = NULL, nloops = 0, autolock = 0;
        if (*r < 0) VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: lockstep auto: a compute module left as it is (%s)", why);
        *r = 0;
        return NULL;
    }
    if (lock && *r == 0) /* the loops changed, no barrier added */
        out = lock, *out_size = lock_size, *r = 1;
    else free(lock);
    if (*r > 0 && nloops && !autolock && !st->inside && !st->entry && !st->control) {
        /* the loops now run invocation 0's trip count, but level 2/3 found it not uniform, so no barrier orders their shared accesses:
         * the flicker such a preset is for stays (RE Village on a heap-clamped vkd3d-proton before OpArrayLength counted) */
        unsigned long k = __atomic_add_fetch(&f->shm_lock_nobar, 1, __ATOMIC_RELAXED);
        if (k <= 16 || !(k & (k - 1)))
            VKB_WARN("SPIR-V fix: shm_barrier: lockstep: module %016llx: %u loop(s) given the trip count of invocation 0 but NO control "
                     "barrier went in (level %d sees the trip count as not uniform; %u memory barrier(s) only); %lu such module(s) so far",
                     (unsigned long long)vkb_spv_app_hash(code, size), nloops, level, st->memory, k);
    }
    if (*r > 0 && nloops) {
        __atomic_add_fetch(&f->shm_lock_modules, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&f->shm_lock_loops, nloops, __ATOMIC_RELAXED);
        if (autolock) __atomic_add_fetch(&f->lock_auto_modules, 1, __ATOMIC_RELAXED);
        VKB_INFO("SPIR-V fix: shm_barrier: lockstep%s: module %016llx: %u strided loop(s) given the trip count of invocation 0%s, "
                 "then %u control barrier(s) inside uniform constructs, %u at entries, %u memory",
                 autolock ? " (automatic)" : "", (unsigned long long)vkb_spv_app_hash(code, size), nloops,
                 shape_b ? " (dxil-spirv shape, level 3)" : "", st->inside, st->entry, st->memory);
    }
    if (st->shared) {
        __atomic_add_fetch(&f->shm_shared, 1, __ATOMIC_RELAXED);
        /* BroadcastFirst / Elect alone (vkd3d-proton's uniform descriptor index) give the same
         * result at any size: counted apart; the rest may count on one */
        *cls = vkb_spv_subgroup_class(code, size, NULL);
        if (*cls == VKB_SG_ANY_SIZE) __atomic_add_fetch(&f->shm_anysize, 1, __ATOMIC_RELAXED);
        if (*cls == VKB_SG_ADAPTS) __atomic_add_fetch(&f->shm_adapts, 1, __ATOMIC_RELAXED);
        if (*cls >= VKB_SG_ADAPTS && !__atomic_fetch_add(&f->shm_subgroup, 1, __ATOMIC_RELAXED))
            VKB_INFO("SPIR-V fix: shm_barrier: a compute shader with shared memory also uses subgroup operations (barriers do "
                     "not fix one that counts on a subgroup size this GPU does not have: VKBRIDGE_WAVE32)");
        __atomic_add_fetch(&f->shm_constructs, st->constructs, __ATOMIC_RELAXED);
        __atomic_add_fetch(&f->shm_uniform, st->uniform, __ATOMIC_RELAXED);
    }
    if (*r < 0) {
        VKB_ONCE(VKB_LOG_WARN, "SPIR-V fix: shm_barrier: a compute module left as it is (%s)", why);
        return NULL;
    }
    if (*r == 0) return NULL;
    if (f->shm_only || f->shm_skip) {
        /* only some modules (by app hash): the others keep their code, and their stats say 0 */
        uint64_t h = vkb_spv_app_hash(code, size);
        /* an automatic lockstep module passes an only-list (theirs); "lockstep" in the list takes every module the rewrite took (ours) */
        int listed = f->shm_only && (autolock || hash_listed(f->shm_only, h) || (f->shm_only_lock && nloops));
        if ((f->shm_only && !listed) || (f->shm_skip && hash_listed(f->shm_skip, h))) {
            __atomic_add_fetch(&f->shm_filtered, 1, __ATOMIC_RELAXED);
            free(out);
            *r = 0;
            st->control = st->inside = st->entry = st->memory = 0;
            return NULL;
        }
    }
    unsigned long before = __atomic_fetch_add(&f->shm_modules, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->shm_control, st->control + st->entry + st->inside, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->shm_inside, st->inside, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->shm_memory, st->memory, __ATOMIC_RELAXED);
    if (!before)
        VKB_INFO("SPIR-V fix: shm_barrier: barriers between shared-memory writes and reads in compute shaders, level %d (first "
                 "module: %u control, %u inside uniform constructs, %u at a construct's entry, %u memory)",
                 f->shm, st->control, st->inside, st->entry, st->memory);
    return out;
}

/* The wave32 rewrite of one module's code; NULL when nothing changes. orig: the app's code (its
 * name in the log). *r: the pass's answer. */
static uint32_t *wave32(vkb_spvfix *f, const uint32_t *code, size_t size, const uint32_t *orig, size_t orig_size, size_t *out_size,
                        vkb_wave32_stats *st, int *r)
{
    memset(st, 0, sizeof(*st));
    *r = 0;
    if (!f->wave32) return NULL;
    uint32_t *out = NULL;
    const char *why = NULL;
    *r = vkb_spv_wave32(code, size, f->shared_limit, &out, out_size, st, &why);
    if (!st->compute) return NULL;
    __atomic_add_fetch(&f->w32_seen, 1, __ATOMIC_RELAXED);
    if (st->cls == VKB_SG_FIXED) __atomic_add_fetch(&f->w32_fixed, 1, __ATOMIC_RELAXED);
    if (st->cls == VKB_SG_ADAPTS) __atomic_add_fetch(&f->w32_adapts, 1, __ATOMIC_RELAXED);
    if (st->cls == VKB_SG_ANY_SIZE) __atomic_add_fetch(&f->w32_anysize, 1, __ATOMIC_RELAXED);
    if (*r < 0) {
        /* each of the first 16 by name: which shaders a game still runs 16 wide */
        if (__atomic_fetch_add(&f->w32_left, 1, __ATOMIC_RELAXED) < 16)
            VKB_INFO("SPIR-V fix: wave32: compute module %016llx left as it is (%s; %u invocations)",
                     (unsigned long long)vkb_spv_app_hash(orig, orig_size), why, st->invocations);
        return NULL;
    }
    if (*r == 0) return NULL;
    unsigned long before = __atomic_fetch_add(&f->w32_modules, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->w32_ops, st->ops, __ATOMIC_RELAXED);
    __atomic_add_fetch(&f->w32_barriers, st->barriers, __ATOMIC_RELAXED);
    if (!before)
        VKB_INFO("SPIR-V fix: wave32: 32-lane subgroups emulated in compute shaders (first module %016llx: %u subgroup operation(s), "
                 "%u built-in(s), %u barrier(s), %u bytes of shared memory, %u invocations)",
                 (unsigned long long)vkb_spv_app_hash(orig, orig_size), st->ops, st->builtins, st->barriers, st->shared, st->invocations);
    return out;
}

/* VKBRIDGE_WAVE32=audit: for a GPU where no wave32 row is proven (a G615 phone's RE2 DX12 flicker), each compute module
 * that may count on a subgroup size is named with its subgroup operations, where they are, and what wave32 would do with it;
 * the module goes to the driver as it came. One line per module (the first 32), totals at the device's end. */
static void wave32_audit(vkb_spvfix *f, const uint32_t *code, size_t size)
{
    if (!f->wave32_audit) return;
    vkb_wave32_audit au;
    vkb_wave32_stats st;
    const char *why = NULL;
    int r = vkb_spv_wave32_audit(code, size, f->shared_limit, &au, &st, &why);
    if (!st.compute || st.cls != VKB_SG_FIXED) return;
    unsigned long k = __atomic_fetch_add(&f->w32a_seen, 1, __ATOMIC_RELAXED);
    if (r > 0) __atomic_add_fetch(&f->w32a_would, 1, __ATOMIC_RELAXED);
    if (r < 0) __atomic_add_fetch(&f->w32a_left, 1, __ATOMIC_RELAXED);
    if (au.placed && au.apart) __atomic_add_fetch(&f->w32a_apart, 1, __ATOMIC_RELAXED);
    if (k >= 32) return;
    char ops[512];
    size_t n = 0;
    ops[0] = 0;
    for (unsigned i = 0; i < VKB_W32_OPS && n < sizeof(ops) - 40; i++)
        if (au.op[i]) n += (size_t)snprintf(ops + n, sizeof(ops) - n, "%s%s %u", n ? ", " : "", vkb_spv_wave32_op_name(i), au.op[i]);
    char place[128];
    if (au.placed)
        snprintf(place, sizeof(place), "%u of %u where the workgroup may not be together, %u in called functions", au.apart, au.total,
                 au.in_calls);
    else
        snprintf(place, sizeof(place), "places not known (%u operation(s))", au.total);
    VKB_INFO("SPIR-V audit: wave32: compute module %016llx (%u invocations): %s; subgroup ops: %s; wave32 would %s%s%s",
             (unsigned long long)vkb_spv_app_hash(code, size), st.invocations, place, n ? ops : "none counted",
             r > 0 ? "emulate it" : r < 0 ? "leave it as it is (" : "not touch it", r < 0 && why ? why : "", r < 0 ? ")" : "");
}

/* The rewrites of one module's code (per-vertex blocks when pervertex, then wg_init, then wg_zero, then
 * shl_barrier, then shm_barrier, then wave32): new
 * code (malloc'd) or NULL when nothing changes. shl_barrier's output is named by the code it came
 * from (vkb_errata_spv_origin); the per-vertex rewrite's keeps its own name, as before. */
/* re4cull (DIAG, VKBRIDGE_RE4_CULL_ALL; spirv_re4cull.h): a listed module (the game's code hash) gets its edit */
static uint32_t *re4cull(vkb_spvfix *f, const uint32_t *code, size_t size, size_t *out_size)
{
    const uint64_t *l = f->re4cull == VKB_RE4CULL_KEEP_ALL ? f->re4cull_cs : f->re4cull_fs;
    unsigned n = f->re4cull == VKB_RE4CULL_KEEP_ALL ? f->re4cull_ncs : f->re4cull_nfs, k;
    uint64_t h = vkb_spv_app_hash(code, size);
    for (k = 0; k < n && l[k] != h; k++) {}
    if (k == n) return NULL;
    const char *why = NULL;
    uint32_t *out = vkb_re4cull_rewrite(code, size, f->re4cull, out_size, &why);
    if (out) {
        __atomic_add_fetch(&f->re4cull_done, 1, __ATOMIC_RELAXED);
        VKB_INFO("re4cull: device %u: module h-%016llx: %s (VKBRIDGE_RE4_CULL_ALL=%d)", f->dev_id, (unsigned long long)h,
                 f->re4cull == VKB_RE4CULL_KEEP_ALL ? "the compaction keeps every record (its visibility test made true)"
                                                     : "the occlusion test runs before the depth test (EarlyFragmentTests removed)", f->re4cull);
    } else {
        __atomic_add_fetch(&f->re4cull_left, 1, __ATOMIC_RELAXED);
        VKB_INFO("re4cull: device %u: module h-%016llx listed but left: %s (VKBRIDGE_RE4_CULL_ALL=%d)", f->dev_id, (unsigned long long)h,
                 why ? why : "?", f->re4cull);
    }
    return out;
}

static unsigned hash_list(const char *s, uint64_t *out, unsigned cap)
{
    unsigned n = 0;
    while (s && *s && n < cap) {
        while (*s == ',' || *s == ' ' || *s == ';') s++;
        if (!strncmp(s, "h-", 2)) s += 2;
        char *e;
        unsigned long long v = strtoull(s, &e, 16);
        if (e == s) break;
        if (v) out[n++] = v;
        s = e;
    }
    return n;
}

static uint32_t *rewrite(vkb_spvfix *f, const uint32_t *code, size_t size, int pervertex, size_t *out_size)
{
    size_t s1 = 0, s2 = 0;
    wave32_audit(f, code, size); /* the app's own code; never changes it */
    uint32_t *c1 = subst_code(f, code, size, &s1), *c2;
    if (!c1 && f->nmsenc) c1 = vkb_nmsenc_code(f->dev_id, code, size, &s1); /* the game's own bytes, before every other rewrite */
    if (c1) vkb_errata_spv_origin(c1, s1, code, size);
    /* re4cull (DIAG): on the game's own code, before every other rewrite (its patterns are the game's) */
    if (f->re4cull && !c1 && (c2 = re4cull(f, code, size, &s2))) {
        vkb_errata_spv_origin(c2, s2, code, size);
        c1 = c2, s1 = s2;
    }
    /* descriptor-taking functions inlined first: what the other rewrites and the driver see has no such call */
    if ((c2 = desc_inline(f, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    if ((c2 = prim_id(f, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    if (f->uhalf && (c2 = unpack_half(f, c1 ? c1 : code, c1 ? s1 : size, &s2, 0))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    if (f->fixes && f->pervertex_fold && pervertex && (c2 = wrap_pervertex(c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* wls_guard before wg_init / wg_zero: they zero the padded array (and their own loops are in range) */
    if ((c2 = wls_guard(f, c1 ? c1 : code, c1 ? s1 : size, f->wlsguard ? vkb_spv_app_hash(code, size) : 0, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    c2 = wg_init(f, c1 ? c1 : code, c1 ? s1 : size, &s2);
    if (c2) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* wg_zero after wg_init: what wg_init spread over the invocations has no initializer left, so wg_zero
     * takes only the modules wg_init declined (entry points sharing a function, unknown types, ...) */
    if ((c2 = wg_zero(f, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    c2 = shl_barrier(f, c1 ? c1 : code, c1 ? s1 : size, &s2);
    if (c2) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    vkb_shmbarrier_stats ss;
    int sr, cls;
    c2 = shm_barrier(f, c1 ? c1 : code, c1 ? s1 : size, &s2, &ss, &sr, &cls);
    if (c2) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    vkb_wave32_stats ws;
    int wr;
    c2 = wave32(f, c1 ? c1 : code, c1 ? s1 : size, code, size, &s2, &ws, &wr);
    if (c2) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    if (f->shm_dump && (ss.shared || (ws.compute && ws.cls >= VKB_SG_ADAPTS)))
        save_shared(f, code, size, sr, &ss, ss.shared ? cls : ws.cls, wr);
    /* remat after the rewrites that add code (none of them loads descriptors in loops, but the driver gets their output) */
    if ((c2 = remat(f, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* heap_clamp before robust_ssbo (robust_ssbo's block chains then use the clamped index) */
    if ((c2 = heap_clamp(f, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* robust_image: image reads (robust_ssbo below looks at storage-buffer loads only; the two never touch the same instruction) */
    if ((c2 = robust_image(f, c1 ? c1 : code, c1 ? s1 : size, code, size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* robust_ssbo last of these: the loads the driver will get (the other rewrites add none) */
    if ((c2 = robust_ssbo(f, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    if ((c2 = live_samples(f, c1 ? c1 : code, c1 ? s1 : size, f->ls_only ? vkb_spv_app_hash(code, size) : 0, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* tess_level_copy: TCS modules only (the pass looks at the execution model) */
    if ((c2 = tess_level(f, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* re8va last (a diagnosis probe, off unless VKBRIDGE_RE8VA): it tests the writes of the code the driver gets */
    if (f->lowva && (c2 = vkb_lowva_rewrite(f->lowva, c1 ? c1 : code, c1 ? s1 : size, vkb_spv_app_hash(code, size), &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* w3_selarr after every other rewrite: it is keyed on the exact bytes the driver gets */
    if ((c2 = w3_selarr(f, code, size, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    /* spill_remat likewise (other modules than w3_selarr's) */
    if ((c2 = spill_remat(f, code, size, c1 ? c1 : code, c1 ? s1 : size, &s2))) {
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    if (f->uhalf_imitate && (c2 = unpack_half(f, c1 ? c1 : code, c1 ? s1 : size, &s2, VKB_UNPACK_HALF_IMITATE))) { /* last: the "driver" */
        vkb_errata_spv_origin(c2, s2, c1 ? c1 : code, c1 ? s1 : size);
        free(c1);
        c1 = c2, s1 = s2;
    }
    if (c1) *out_size = s1;
    return c1;
}

/* New code a pipeline call uses in place of a stage's inline module; freed after the call */
typedef struct {
    uint32_t **p;
    unsigned n, cap;
} repl_list;

static void repl_add(repl_list *l, uint32_t *code)
{
    if (l->n == l->cap) {
        unsigned cap = l->cap ? l->cap * 2 : 16;
        uint32_t **p = realloc(l->p, cap * sizeof(*p));
        if (!p) return; /* (never: the new code stays in use, leaked) */
        l->p = p, l->cap = cap;
    }
    l->p[l->n++] = code;
}

static void repl_free(repl_list *l)
{
    for (unsigned k = 0; k < l->n; k++) free(l->p[k]);
    free(l->p);
}

/* A stage's inline modules rewritten (the create infos are the server's own copies: changed in place) */
static void rewrite_stage(vkb_spvfix *f, const VkPipelineShaderStageCreateInfo *st, repl_list *l)
{
    int pervertex = (st->stage & (VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT |
                                  VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)) != 0;
    if (!f->shl && !f->shm && !f->lock_auto && !f->wave32 && !f->wave32_audit && !f->subst && !f->nmsenc && !f->wginit && !f->wgzero && !f->wlsguard && !f->remat && !f->rssbo && !f->rimage && !f->hclamp && !f->livesamples && !f->tesslvl && !f->lowva && !f->primid && !f->uhalf && !f->uhalf_imitate && !f->w3sel && !f->sprm && !f->re4cull && !(f->fixes && pervertex)) return;
    for (VkBaseInStructure *b = (VkBaseInStructure *)st->pNext; b; b = (VkBaseInStructure *)b->pNext) {
        if (b->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) continue;
        VkShaderModuleCreateInfo *mi = (VkShaderModuleCreateInfo *)b;
        size_t sz = 0;
        uint32_t *code = rewrite(f, mi->pCode, mi->codeSize, pervertex, &sz);
        if (!code) continue;
        repl_add(l, code);
        mi->pCode = code;
        mi->codeSize = sz;
    }
}

static VkResult VKAPI_CALL fx_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *in_ci, const VkAllocationCallbacks *a,
                                                 VkShaderModule *out)
{
    vkb_spvfix *f = cur();
    if (f->fixes) note(f, fix_module((uint32_t *)in_ci->pCode, in_ci->codeSize));
    VkShaderModuleCreateInfo wrapped;
    const VkShaderModuleCreateInfo *ci = in_ci;
    size_t wsize = 0;
    uint32_t *wcode = rewrite(f, in_ci->pCode, in_ci->codeSize, 1, &wsize);
    if (wcode) {
        wrapped = *in_ci;
        wrapped.pCode = wcode;
        wrapped.codeSize = wsize;
        ci = &wrapped;
    }
    VkResult r = f->create_module(device, ci, a, out);
    if (r != VK_SUCCESS) {
        dump_code(f, ci->pCode, ci->codeSize, "vkCreateShaderModule failed", "module");
        free(wcode);
        return r;
    }
    vkb_code *copy = vkb_code_put(ci->pCode, ci->codeSize);
    if (copy) {
        pthread_mutex_lock(&f->lock);
        kept_module *k = &f->kept[f->next_kept++ % KEEP];
        vkb_code *old = k->code;
        *k = (kept_module){*out, copy};
        pthread_mutex_unlock(&f->lock);
        vkb_code_unref(old);
    }
    free(wcode);
    return r;
}

static void dump_stage(vkb_spvfix *f, const VkPipelineShaderStageCreateInfo *st, VkResult r)
{
    char why[96];
    snprintf(why, sizeof(why), "pipeline creation failed (%d), stage 0x%x", r, st->stage);
    for (const VkBaseInStructure *b = st->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *mi = (const void *)b;
            dump_code(f, mi->pCode, mi->codeSize, why, stage_tag(st->stage));
            return;
        }
    pthread_mutex_lock(&f->lock);
    /* newest first: a destroyed module's handle comes back for the next one made (issue #11's
     * dumps showed one handle as the VS of one pipeline and the FS of the next: the oldest entry
     * with the handle was taken) */
    for (int j = 1; j <= KEEP; j++) {
        kept_module *k = &f->kept[(f->next_kept - j) % KEEP];
        if (k->module == st->module && k->code) {
            dump_code(f, vkb_code_words(k->code), vkb_code_size(k->code), why, stage_tag(st->stage));
            break;
        }
    }
    pthread_mutex_unlock(&f->lock);
}

static VkResult VKAPI_CALL fx_CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                      const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                      VkPipeline *out)
{
    vkb_spvfix *f = cur();
    /* Inline modules (in the request's buffer) that need a rewrite (per-vertex blocks, shl_barrier)
     * get new code for the call. */
    repl_list repl = {0};
    for (uint32_t i = 0; i < n; i++) {
        if (f->fixes) fix_stages(f, ci[i].stageCount, ci[i].pStages);
        for (uint32_t s = 0; s < ci[i].stageCount; s++) rewrite_stage(f, &ci[i].pStages[s], &repl);
    }
    VkResult r = f->create_gfx(device, cache, n, ci, a, out);
    if (r < 0)
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t s = 0; s < ci[i].stageCount; s++) dump_stage(f, &ci[i].pStages[s], r);
    repl_free(&repl);
    return r;
}

static VkResult VKAPI_CALL fx_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                     const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                     VkPipeline *out)
{
    vkb_spvfix *f = cur();
    repl_list repl = {0};
    for (uint32_t i = 0; i < n; i++) {
        if (f->fixes) fix_stages(f, 1, &ci[i].stage);
        rewrite_stage(f, &ci[i].stage, &repl);
    }
    VkResult r = f->create_compute(device, cache, n, ci, a, out);
    if (r < 0)
        for (uint32_t i = 0; i < n; i++) dump_stage(f, &ci[i].stage, r);
    repl_free(&repl);
    return r;
}

static VkResult VKAPI_CALL fx_CreateSampler(VkDevice device, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *out)
{
    vkb_spvfix *f = cur();
    VkResult r = f->create_sampler(device, ci, a, out);
    if (r != VK_SUCCESS) return r;
    for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
        if (b->sType == VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO) {
            pthread_mutex_lock(&f->lock);
            if (f->nycbcr < sizeof(f->ycbcr) / sizeof(f->ycbcr[0])) f->ycbcr[f->nycbcr++] = *out;
            if (!f->plain && f->ycbcr_swap) {
                VkSamplerCreateInfo pi = *ci;
                pi.pNext = NULL;
                if (f->create_sampler(device, &pi, NULL, &f->plain) != VK_SUCCESS) f->plain = VK_NULL_HANDLE;
            }
            pthread_mutex_unlock(&f->lock);
        }
    return r;
}

static void VKAPI_CALL fx_DestroySampler(VkDevice device, VkSampler s, const VkAllocationCallbacks *a)
{
    vkb_spvfix *f = cur();
    pthread_mutex_lock(&f->lock);
    for (unsigned i = 0; i < f->nycbcr; i++)
        if (f->ycbcr[i] == s) f->ycbcr[i] = f->ycbcr[--f->nycbcr];
    pthread_mutex_unlock(&f->lock);
    f->destroy_sampler(device, s, a);
}

static int is_ycbcr(vkb_spvfix *f, VkSampler s)
{
    for (unsigned i = 0; i < f->nycbcr; i++)
        if (f->ycbcr[i] == s) return 1;
    return 0;
}

/* A layout's count in one of the lists; 0 when not there. Under f->lock. */
static unsigned y_find(const struct ycbcr_layout *l, unsigned n, uint64_t h)
{
    for (unsigned i = 0; i < n; i++)
        if (l[i].layout == h) return l[i].n;
    return 0;
}

static void y_add(struct ycbcr_layout *l, unsigned *n, unsigned cap, uint64_t h, unsigned count)
{
    for (unsigned i = 0; i < *n; i++)
        if (l[i].layout == h) {
            l[i].n = count;
            return;
        }
    if (*n < cap) l[(*n)++] = (struct ycbcr_layout){h, count};
}

static void y_drop(struct ycbcr_layout *l, unsigned *n, uint64_t h)
{
    for (unsigned i = 0; i < *n; i++)
        if (l[i].layout == h) {
            l[i] = l[--*n];
            return;
        }
}

static VkResult VKAPI_CALL fx_CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *ci,
                                                        const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
    vkb_spvfix *f = cur();
    pthread_mutex_lock(&f->lock);
    int any = 0;
    unsigned kept = 0; /* YCbCr samplers left in compute bindings: what the driver gets */
    for (uint32_t i = 0; i < ci->bindingCount && f->nycbcr; i++) {
        const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
        if (!(b->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) || !b->pImmutableSamplers) continue;
        for (uint32_t k = 0; k < b->descriptorCount; k++)
            if (is_ycbcr(f, b->pImmutableSamplers[k])) {
                if (f->ycbcr_swap && f->plain) {
                    /* The binding array lives in the request's buffer: swapped in place. */
                    ((VkSampler *)b->pImmutableSamplers)[k] = f->plain;
                    any = 1;
                } else {
                    kept++;
                }
            }
    }
    pthread_mutex_unlock(&f->lock);
    static int told;
    if (any && !__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED))
        VKB_WARN("compute layout: immutable YCbCr samplers replaced (this GPU cannot build such pipelines); NV12 surfaces lose YCbCr "
                 "conversion");
    if (f->hclamp) { /* H1: the largest variable-count binding per descriptor type */
        const VkDescriptorSetLayoutBindingFlagsCreateInfo *bf = NULL;
        for (const VkBaseInStructure *b = ci->pNext; b; b = b->pNext)
            if (b->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) bf = (const void *)b;
        for (uint32_t i = 0; bf && i < ci->bindingCount && i < bf->bindingCount; i++) {
            const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
            if (!(bf->pBindingFlags[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT) || (uint32_t)b->descriptorType > 10) continue;
            uint32_t *slot = &f->hc_max[b->descriptorType], old = __atomic_load_n(slot, __ATOMIC_RELAXED);
            while (b->descriptorCount > old && !__atomic_compare_exchange_n(slot, &old, b->descriptorCount, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                ;
        }
    }
    VkResult r = f->create_dsl(device, ci, a, out);
    if (r == VK_SUCCESS && kept) {
        pthread_mutex_lock(&f->lock);
        y_add(f->dsl_y, &f->ndsl_y, 64, (uint64_t)(uintptr_t)*out, kept);
        pthread_mutex_unlock(&f->lock);
    }
    return r;
}

static void VKAPI_CALL fx_DestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout l, const VkAllocationCallbacks *a)
{
    vkb_spvfix *f = cur();
    if (__atomic_load_n(&f->ndsl_y, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&f->lock);
        y_drop(f->dsl_y, &f->ndsl_y, (uint64_t)(uintptr_t)l);
        pthread_mutex_unlock(&f->lock);
    }
    f->destroy_dsl(device, l, a);
}

static VkResult VKAPI_CALL fx_CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a,
                                                   VkPipelineLayout *out)
{
    vkb_spvfix *f = cur();
    VkResult r = f->create_pl(device, ci, a, out);
    if (r != VK_SUCCESS || !__atomic_load_n(&f->ndsl_y, __ATOMIC_RELAXED)) return r;
    pthread_mutex_lock(&f->lock);
    unsigned n = 0;
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) n += y_find(f->dsl_y, f->ndsl_y, (uint64_t)(uintptr_t)ci->pSetLayouts[i]);
    if (n) y_add(f->pl_y, &f->npl_y, 64, (uint64_t)(uintptr_t)*out, n);
    pthread_mutex_unlock(&f->lock);
    return r;
}

static void VKAPI_CALL fx_DestroyPipelineLayout(VkDevice device, VkPipelineLayout l, const VkAllocationCallbacks *a)
{
    vkb_spvfix *f = cur();
    if (__atomic_load_n(&f->npl_y, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&f->lock);
        y_drop(f->pl_y, &f->npl_y, (uint64_t)(uintptr_t)l);
        pthread_mutex_unlock(&f->lock);
    }
    f->destroy_pl(device, l, a);
}

/* The immutable YCbCr samplers a pipeline layout gave the driver in its compute bindings. */
static unsigned layout_ycbcr(vkb_srv_table *t, VkPipelineLayout l)
{
    vkb_spvfix *f = t ? t->spvfix : NULL;
    if (!f || !__atomic_load_n(&f->npl_y, __ATOMIC_RELAXED)) return 0;
    pthread_mutex_lock(&f->lock);
    unsigned n = y_find(f->pl_y, f->npl_y, (uint64_t)(uintptr_t)l);
    pthread_mutex_unlock(&f->lock);
    return n;
}

/* Each refused compute pipeline named once (module and specialization), with its result, its specialization constants and its
 * layout's YCbCr samplers (a player log: PowerVR refused 6 of gamescope's 144 composite pipelines with -13 every Steam session
 * and only the first failure was logged, so which 6 was unknown). Log only; at most 64 distinct pipelines named. */
static void name_refused(vkb_srv_table *t, vkb_spvfix *f, const VkComputePipelineCreateInfo *ci, VkResult r)
{
    const VkSpecializationInfo *sp = ci->stage.pSpecializationInfo;
    uint64_t k = 0xcbf29ce484222325ull ^ (uint64_t)(uintptr_t)ci->stage.module;
    char consts[192] = "";
    size_t len = 0;
    uint32_t nc = sp ? sp->mapEntryCount : 0;
    for (uint32_t i = 0; i < nc && sp->pMapEntries; i++) {
        const VkSpecializationMapEntry *e = &sp->pMapEntries[i];
        uint32_t v = 0;
        if (sp->pData && e->offset + (e->size < 4 ? e->size : 4) <= sp->dataSize)
            memcpy(&v, (const char *)sp->pData + e->offset, e->size < 4 ? e->size : 4);
        k = (k ^ e->constantID) * 0x100000001b3ull, k = (k ^ v) * 0x100000001b3ull;
        if (len + 24 < sizeof(consts)) len += (size_t)snprintf(consts + len, sizeof(consts) - len, " %u=%u", e->constantID, v);
    }
    pthread_mutex_lock(&f->lock);
    int seen = 0;
    for (unsigned i = 0; i < f->nrefused; i++) seen |= f->refused[i] == k;
    if (!seen && f->nrefused < 64) f->refused[f->nrefused++] = k;
    else seen = 1;
    pthread_mutex_unlock(&f->lock);
    if (seen) return;
    VKB_WARN("device %u: compute pipeline refused by the driver (%d): specialization %u constant(s)%s; layout YCbCr samplers %u", t->id, r,
             nc, consts, layout_ycbcr(t, ci->layout));
}

void vkb_spvfix_compute_failed(vkb_srv_table *t, uint32_t n, const VkComputePipelineCreateInfo *ci, VkResult r)
{
    vkb_spvfix *f = t ? t->spvfix : NULL;
    if (!f) return;
    for (uint32_t i = 0; i < n && ci; i++) name_refused(t, f, &ci[i], r);
    if (__atomic_exchange_n(&f->told_fail, 1, __ATOMIC_RELAXED)) return;
    unsigned y = 0;
    for (uint32_t i = 0; i < n && !y; i++) y = layout_ycbcr(t, ci[i].layout);
    VKB_WARN("device %u: compute pipeline failed (%d): layout has %u immutable YCbCr sampler(s)%s (first failure; YCbCr compute "
             "samplers %s)", t->id, r, y, n > 1 ? " (a batch)" : "", f->ycbcr_swap ? "swapped" : "kept");
}

/* VKBRIDGE_FAKE_MISSING=ycbcrcompute (host tests): a driver that cannot build a compute pipeline
 * whose layout holds immutable YCbCr samplers, as the Xclipse 960 (VK_ERROR_UNKNOWN, after its
 * compiler has run). Installed beneath every layer, before the crash guard, so the bridge's
 * report and logs see it as a driver failure; the count is the one the layouts reached the
 * driver with (after the swap).
 * VKBRIDGE_FAKE_MISSING=ycbcrcache: PowerVR's form of it, as the Pixel 10 Pro XL's DXT 25.1@6794074
 * did (a player log, sessions 04-07): refused (VK_ERROR_UNKNOWN) with an empty pipeline cache, but with a
 * cache made from saved data the build faults (NULL+0x930, vulkan.powervr.so+0x88704), and the lock
 * that build held stays held: every later compute pipeline with that cache spins until the compile
 * watchdog cuts it off (gamescope's composite pipelines, a black screen at every second start). */
#define FAKE_Y_LOADED 32
static struct {
    VkDevice device;
    vkb_srv_table *t;
    PFN_vkCreateComputePipelines next;
    PFN_vkCreatePipelineCache next_cache;
    int pvr;                                 /* ycbcrcache */
    VkPipelineCache loaded[FAKE_Y_LOADED];   /* caches made from saved data (ycbcrcache) */
    unsigned nloaded;
    VkPipelineCache wedged;                  /* the cache the faulted build held (ycbcrcache) */
} fake_y[16];

static int fake_slot(VkDevice device)
{
    for (int i = 0; i < 16; i++)
        if (__atomic_load_n(&fake_y[i].device, __ATOMIC_ACQUIRE) == device) return i;
    return 0;
}

static int fake_loaded(int s, VkPipelineCache c)
{
    unsigned n = __atomic_load_n(&fake_y[s].nloaded, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; c && i < n && i < FAKE_Y_LOADED; i++)
        if (__atomic_load_n(&fake_y[s].loaded[i], __ATOMIC_RELAXED) == c) return 1;
    return 0;
}

static VkResult VKAPI_CALL fake_CreatePipelineCache(VkDevice device, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a,
                                                    VkPipelineCache *out)
{
    int s = fake_slot(device);
    VkResult r = fake_y[s].next_cache(device, ci, a, out);
    if (r == VK_SUCCESS && ci->initialDataSize) {
        unsigned k = __atomic_fetch_add(&fake_y[s].nloaded, 1, __ATOMIC_ACQ_REL);
        if (k < FAKE_Y_LOADED) __atomic_store_n(&fake_y[s].loaded[k], *out, __ATOMIC_RELEASE);
    }
    return r;
}

static VkResult VKAPI_CALL fake_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                      const VkComputePipelineCreateInfo *ci, const VkAllocationCallbacks *a,
                                                      VkPipeline *out)
{
    int s = fake_slot(device);
    VkResult r = VK_SUCCESS;
    for (uint32_t i = 0; i < n; i++) {
        if (fake_y[s].pvr && cache && cache == __atomic_load_n(&fake_y[s].wedged, __ATOMIC_ACQUIRE)) {
            /* the lock the faulted build held: spins until the compile watchdog jumps out */
            for (volatile unsigned long k = 0;; k++) {
            }
        }
        if (layout_ycbcr(fake_y[s].t, ci[i].layout)) {
            if (fake_y[s].pvr && fake_loaded(s, cache)) {
                __atomic_store_n(&fake_y[s].wedged, cache, __ATOMIC_RELEASE);
                volatile uintptr_t at = 0x930; /* through a variable: no array-bounds warning on a constant address */
                *(volatile int *)at = 1;       /* PowerVR's fault, inside the guarded call */
            }
            out[i] = VK_NULL_HANDLE;
            r = VK_ERROR_UNKNOWN;
            continue;
        }
        VkResult ri = fake_y[s].next(device, cache, 1, &ci[i], a, &out[i]);
        if (ri < 0) out[i] = VK_NULL_HANDLE;
        if (ri != VK_SUCCESS && r == VK_SUCCESS) r = ri;
    }
    return r;
}

void vkb_spvfix_fake_init(vkb_srv_table *t)
{
    int pvr = vkb_emu_faked("ycbcrcache");
    if (!(pvr || vkb_emu_faked("ycbcrcompute")) || !t->real.vkCreateComputePipelines || (pvr && !t->real.vkCreatePipelineCache)) return;
    for (int i = 0; i < 16; i++)
        if (!fake_y[i].device || fake_y[i].device == t->device) {
            fake_y[i].t = t;
            fake_y[i].next = t->real.vkCreateComputePipelines;
            fake_y[i].pvr = pvr;
            fake_y[i].nloaded = 0;
            fake_y[i].wedged = VK_NULL_HANDLE;
            if (pvr) {
                fake_y[i].next_cache = t->real.vkCreatePipelineCache;
                if (t->dt.vkCreatePipelineCache == t->real.vkCreatePipelineCache) t->dt.vkCreatePipelineCache = fake_CreatePipelineCache;
                t->real.vkCreatePipelineCache = fake_CreatePipelineCache;
            }
            __atomic_store_n(&fake_y[i].device, t->device, __ATOMIC_RELEASE);
            if (t->dt.vkCreateComputePipelines == t->real.vkCreateComputePipelines) t->dt.vkCreateComputePipelines = fake_CreateComputePipelines;
            t->real.vkCreateComputePipelines = fake_CreateComputePipelines;
            VKB_INFO("device %u: imitating a driver that cannot build compute pipelines with immutable YCbCr samplers%s "
                     "(VKBRIDGE_FAKE_MISSING=%s)", t->id, pvr ? ", and faults building one with a reloaded pipeline cache (PowerVR)" : "",
                     pvr ? "ycbcrcache" : "ycbcrcompute");
            return;
        }
}

void vkb_spvfix_device_init(vkb_srv_table *t)
{
    VkPhysicalDeviceProperties p;
    t->real.vkGetPhysicalDeviceProperties(t->physical, &p);
    const char *env = vkb_srv_env("VKBRIDGE_SPIRV_FIX");
    /* Arm's driver (by driverID: not Mesa PanVK, also vendor 0x13B5; server_driverid.c), or a GPU the
     * startup probe saw fold DXVK's guard at the defaults (server_probe.c) */
    int arm = vkb_arm_driver(&t->real, t->physical, t->api_version);
    int on = env ? strcmp(env, "0") != 0 : arm || vkb_probe_flag(VKB_PROBE_FLAG_SPIRV_FIX);
    /* Mali's COMPILER rewrites (shl_barrier, wg_init, wg_zero) work around Arm's shader compiler: only on Arm's own GPUs
     * (vendor 0x13B5). Huawei's Maleoon reports Arm's driverID (ARM_PROPRIETARY) but compiles with Huawei's compiler
     * (libbishenggpucompiler): on Maleoon 910 gamescope's composite shader, rewritten by shl_barrier (a zero-count
     * OpBitFieldInsert after each constant shift), crashed it in vkCreateComputePipelines (players' logs:
     * libbishenggpucompiler_v200.so+0x136683c) and Steam never showed. Every Mali (0x13B5) is as before. */
    int arm_gpu = arm && p.vendorID == 0x13B5u;
    if (arm && !arm_gpu)
        VKB_INFO("device %u: Mali's compiler rewrites (shl_barrier, wg_init, wg_zero) off: Arm's driver on a GPU that is not Arm's (vendor 0x%x)",
                 t->id, p.vendorID);
    /* The per-vertex block fold of geometry/tessellation shaders works around Mali's compiler too ('Mali may crash on it'):
     * Huawei's Maleoon refuses Zink's VS+GS+FS pipelines with our folded GS (-1; player logs: every steamwebhelper,
     * plasmashell, systemsettings; Steam never shows). Off where Arm's driverID sits on a GPU that is not Arm's; every Mali and
     * every probe-flag GPU as before. VKBRIDGE_PERVERTEX_FOLD=0/1 overrides. */
    const char *pv_env = vkb_srv_env("VKBRIDGE_PERVERTEX_FOLD");
    int pv_fold = pv_env && *pv_env ? strcmp(pv_env, "0") != 0 : !(arm && !arm_gpu);
    if (arm && !arm_gpu && !(pv_env && *pv_env))
        VKB_INFO("device %u: per-vertex block fold of geometry/tessellation shaders off: Arm's driver on a GPU that is not Arm's (vendor 0x%x)",
                 t->id, p.vendorID);
    /* shl_barrier: Arm's driver (a no-op the compiler cannot fold; the cost is one ALU op per constant
     * shift and, once, the driver's pipeline cache entries of the modules it changes) */
    const char *shl_env = vkb_srv_env("VKBRIDGE_SHL_BARRIER");
    int shl = shl_env && *shl_env ? strcmp(shl_env, "0") != 0 : arm_gpu;
    /* wg_init: Arm's driver (its zero initializers are slow; zeroing in the shader is the same result) */
    const char *wg_env = vkb_srv_env("VKBRIDGE_WG_INIT");
    int wginit = wg_env && *wg_env ? strcmp(wg_env, "0") != 0 : arm_gpu;
    const char *wgz_env = vkb_srv_env("VKBRIDGE_WG_ZERO");
    int wgz = wgz_env && *wgz_env ? strcmp(wgz_env, "0") != 0 : arm_gpu;
    /* wls_guard: Mali (an out-of-range shared-memory index faults the GPU job). Off unless asked for until its
     * cost is timed on a device. The default, one line (arm_gpu = on for Arm's GPUs): */
    int wls_default = 0;
    const char *wls_env = vkb_srv_env("VKBRIDGE_WLS_GUARD");
    int wls = wls_env && *wls_env ? (!strcmp(wls_env, "audit") ? 2 : strcmp(wls_env, "0") != 0) : wls_default;
    /* not asked either way: learned from this game's own GPU faults (server_wlsauto.c; on unless VKBRIDGE_WLS_AUTO=0) */
    int wls_learned = !(wls_env && *wls_env) && !wls && arm_gpu && vkb_wlsauto_device(t, &p);
    if (wls_learned) wls = 1;
    /* remat: Mali (a descriptor loaded in a loop and used where the loop is left faults its compiler; others untouched) */
    const char *rm_env = vkb_srv_env("VKBRIDGE_SPIRV_REMAT");
    int rmt = rm_env && *rm_env ? strcmp(rm_env, "0") != 0 : arm_gpu;
    /* inline: Huawei's BiSheng compiler (vendor 0x19E5) crashes on a descriptor picked by a runtime index and passed into a function
     * (issue #95); nobody else needs it: off on Mali (0x13B5) and everything else. VKBRIDGE_SPIRV_INLINE=1/0 overrides. */
    const char *inl_env = vkb_srv_env("VKBRIDGE_SPIRV_INLINE");
    int inl = inl_env && *inl_env ? strcmp(inl_env, "0") != 0 : p.vendorID == 0x19E5u;
    if (inl)
        VKB_INFO("device %u: descriptor-parameter inlining on (functions that take a sampler or image are inlined at their calls: Huawei's compiler "
                 "crashes on them)%s", t->id, inl_env && *inl_env ? " (VKBRIDGE_SPIRV_INLINE)" : "");
    /* primid: Huawei's Maleoon 920 driver refuses a module whose entry point lists two PrimitiveId inputs (zink's provoking-vertex emulation
     * geometry shader in Steam's browser: GitHub #68, a help thread; invalid SPIR-V that Mali and lavapipe build): one kept, on 0x19E5 only.
     * VKBRIDGE_SPIRV_PRIMID=1/0 overrides. */
    const char *pid_env = vkb_srv_env("VKBRIDGE_SPIRV_PRIMID");
    int pid = pid_env && *pid_env ? strcmp(pid_env, "0") != 0 : p.vendorID == 0x19E5u;
    /* unpack_half: FSR 3.1 frame generation's black generated frames on Mali (spirv_unpackhalf.h): Arm's driver on Arm's GPUs (the same value
     * for every input, in the few modules with the pattern). VKBRIDGE_UNPACK_HALF=1/0 overrides. */
    const char *uh_env = vkb_srv_env("VKBRIDGE_UNPACK_HALF"), *ui_env = vkb_srv_env("VKBRIDGE_TEST_UNPACK_HALF");
    int uhalf = uh_env && *uh_env ? strcmp(uh_env, "0") != 0 : arm_gpu, uhalf_imi = ui_env && *ui_env && strcmp(ui_env, "0") != 0;
    if (uh_env && *uh_env) VKB_INFO("device %u: unpack_half %s (VKBRIDGE_UNPACK_HALF)", t->id, uhalf ? "on" : "off");
    /* w3_selarr: Arm's 5th-generation GPUs (Mali-G310 .. G925, G1: three-digit or one-digit names; timed faster on a G720 and a G925);
     * not on the Mali-G57/G68/G77/G78 (not timed; malioc shows no gain there), Bifrost cannot build W3's shaders at all.
     * VKBRIDGE_W3_SELARR=1/0 overrides. */
    const char *w3_env = vkb_srv_env("VKBRIDGE_W3_SELARR");
    int w3gen5 = 0;
    for (const char *g = p.deviceName; *g; g++)
        if (*g == 'G' && g[1] >= '0' && g[1] <= '9') {
            unsigned d = 0;
            while (g[1 + d] >= '0' && g[1 + d] <= '9') d++;
            w3gen5 = d != 2;
            break;
        }
    int w3sel = w3_env && *w3_env ? strcmp(w3_env, "0") != 0 : arm_gpu && w3gen5;
    if (w3_env && *w3_env) VKB_INFO("device %u: w3_selarr %s (VKBRIDGE_W3_SELARR)", t->id, w3sel ? "on" : "off");
    /* spill_remat: the same GPUs as w3_selarr (timed on a G720 r44p1; the G925 r49p1 half confirms each row). VKBRIDGE_SPILLREMAT=1/0. */
    const char *sr_env = vkb_srv_env("VKBRIDGE_SPILLREMAT"), *su_env = vkb_srv_env("VKBRIDGE_SPILLREMAT_UNCONFIRMED");
    int sprm = sr_env && *sr_env ? strcmp(sr_env, "0") != 0 : arm_gpu && w3gen5;
    int sprm_unc = su_env && *su_env && strcmp(su_env, "0") != 0;
    if ((sr_env && *sr_env) || sprm_unc)
        VKB_INFO("device %u: spill_remat %s%s (VKBRIDGE_SPILLREMAT)", t->id, sprm ? "on" : "off", sprm_unc ? ", unconfirmed rows too" : "");
    if (pid)
        VKB_INFO("device %u: PrimitiveId input merge on (a module listing two PrimitiveId inputs keeps one: Huawei's driver refuses it)%s", t->id,
                 pid_env && *pid_env ? " (VKBRIDGE_SPIRV_PRIMID)" : "");
    /* tess_level_copy: Mali drivers before r49 (a TCS reading back its tess levels faults the G720 r44p1's compiler:
     * libGLES_mali.so+0x20ff820, Bright Memory: Infinite and Dark Souls III on the Tab S10+; the G925's r49p1 builds the
     * same pipelines, so r49 on is left as it is); an Arm GPU whose driver version is not decoded gets it too (the same
     * values; the cost is a private copy written beside each tess level store). VKBRIDGE_TESS_LEVEL_COPY=0/1 overrides. */
    const char *tl_env = vkb_srv_env("VKBRIDGE_TESS_LEVEL_COPY");
    int tl_arm = 0, tl_rel = arm_gpu ? vkb_errata_arm_release_pd(t, t->physical, &tl_arm, NULL) : -1;
    int tlc = tl_env && *tl_env ? strcmp(tl_env, "0") != 0 : arm_gpu && tl_rel < 49;
    if (tlc && !(tl_env && *tl_env))
        VKB_INFO("device %u: tess_level_copy on: Mali driver %s%.0d (before r49: a tessellation control shader that reads its tess levels "
                 "back faults the compiler)", t->id, tl_rel < 0 ? "version unknown" : "r", tl_rel < 0 ? 0 : tl_rel);
    /* shm_barrier: only when asked for (a per-game preset): it adds barriers, which cost time */
    const char *shm_env = vkb_srv_env("VKBRIDGE_SHARED_BARRIER");
    int shm = shm_env && *shm_env && strcmp(shm_env, "0") != 0 ? (strcmp(shm_env, "2") ? 1 : 2) : 0;
    /* wave32: only when asked for (a per-game preset), and only where it is needed: it adds
     * barriers and shared memory */
    VkPhysicalDeviceSubgroupProperties sgp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sgp};
    if (t->real.vkGetPhysicalDeviceProperties2 && p.apiVersion >= VK_API_VERSION_1_1) t->real.vkGetPhysicalDeviceProperties2(t->physical, &p2);
    const char *w32_env = vkb_srv_env("VKBRIDGE_WAVE32");
    int w32_force = w32_env && !strcmp(w32_env, "force");
    int w32_audit = w32_env && !strcmp(w32_env, "audit"); /* a log only: no module changed */
    int w32_asked = w32_env && *w32_env && strcmp(w32_env, "0") != 0 && strcmp(w32_env, "off") != 0 && !w32_audit;
    int w32 = w32_asked && (w32_force || (sgp.subgroupSize && sgp.subgroupSize < 32));
    if (w32_asked && !w32)
        VKB_INFO("device %u: wave32 not needed: subgroups are %u wide (VKBRIDGE_WAVE32=force to have it anyway)", t->id, sgp.subgroupSize);
    /* lockstep auto: the RE Engine draw-list compaction race (32-thread groups counting on one 32-lane subgroup) on Arm's driver, whose
     * subgroups are narrower; VKBRIDGE_SHARED_BARRIER_LOCKSTEP=auto asks for it on any GPU */
    const char *lk_env = vkb_srv_env("VKBRIDGE_SHARED_BARRIER_LOCKSTEP");
    /* t87: shipped OFF (unset = today's behaviour on every device); =auto turns it on (it was the default on Arm with subgroups under 32) */
    int lock_auto = lk_env && !strcmp(lk_env, "auto");
    const char *dump_env = vkb_srv_env("VKBRIDGE_SHARED_BARRIER_DUMP");
    int shm_dump = (shm || w32 || lock_auto) && dump_env && *dump_env && strcmp(dump_env, "0") != 0;
    const char *max_env = vkb_srv_env("VKBRIDGE_SHARED_BARRIER_DUMP_MAX");
    const char *only_env = vkb_srv_env("VKBRIDGE_SHARED_BARRIER_ONLY"), *skip_env = vkb_srv_env("VKBRIDGE_SHARED_BARRIER_SKIP");
    const char *subst_env = vkb_srv_env("VKBRIDGE_SPIRV_SUBST");
    int subst = subst_env && *subst_env && strcmp(subst_env, "0") != 0;
    const char *rc_env = vkb_srv_env("VKBRIDGE_RE4_CULL_ALL");
    int re4c = rc_env && (!strcmp(rc_env, "1") || !strcmp(rc_env, "2")) ? atoi(rc_env) : 0;
    /* Compute layouts with immutable YCbCr samplers (gamescope's composite shaders): Mali and
     * Samsung's Xclipse do not build such pipelines (Xclipse 960: 135 of gamescope's 144 fail with
     * VK_ERROR_UNKNOWN, every game black, MaliBridge#20). VKBRIDGE_YCBCR_SWAP=0/1 overrides. */
    const char *yc_env = vkb_srv_env("VKBRIDGE_YCBCR_SWAP");
    int ycs = yc_env && *yc_env ? strcmp(yc_env, "0") != 0 : on || p.vendorID == 0x144D;
    /* re8va: only when asked for (VKBRIDGE_RE8VA=count|guard, a diagnosis probe): it adds a test before every raw-address write */
    struct vkb_lowva *lowva = vkb_lowva_create(t);
    int nmsenc = vkb_nmsenc_wanted(p.vendorID);
    const char *ls_env = vkb_srv_env("VKBRIDGE_SPV_LIVE_SAMPLES");
    int lsm = ls_env && *ls_env && strcmp(ls_env, "0") != 0;
    const char *rs_env = vkb_srv_env("VKBRIDGE_SPV_ROBUST_SSBO");
    int rss = rs_env && *rs_env && strcmp(rs_env, "0") != 0;
    const char *hc_env = vkb_srv_env("VKBRIDGE_SPV_HEAP_CLAMP");
    int hcl = hc_env && *hc_env && strcmp(hc_env, "0") != 0;
    const char *ri_env = vkb_srv_env("VKBRIDGE_SPV_ROBUST_IMAGE");
    int rim = !ri_env || !*ri_env || !strcmp(ri_env, "0") ? 0 : !strcmp(ri_env, "2") || !strcmp(ri_env, "comp") ? 2 :
              !strcmp(ri_env, "3") || !strcmp(ri_env, "gfx") ? 3 : 1;
    int spv = re4c || rim || hcl || lsm || rss || on || shl || wginit || wls || shm || w32 || w32_audit || subst || nmsenc || wgz || rmt || tlc || inl || pid || uhalf || uhalf_imi || w3sel || sprm || lowva || lock_auto;
    /* Installed on every GPU: the sampler and layout hooks count YCbCr samplers for the failure
     * line (they run when such objects are made, never per frame); the module and pipeline hooks
     * only where a SPIR-V change is on (they keep copies of every module). */
    if (!t->dt.vkCreateShaderModule || !t->dt.vkCreateSampler || !t->dt.vkDestroySampler || !t->dt.vkCreateDescriptorSetLayout ||
        !t->dt.vkDestroyDescriptorSetLayout || !t->dt.vkCreatePipelineLayout || !t->dt.vkDestroyPipelineLayout) {
        vkb_lowva_destroy(lowva);
        return;
    }
    vkb_spvfix *f = calloc(1, sizeof(*f));
    if (!f) {
        vkb_lowva_destroy(lowva);
        return;
    }
    f->lowva = lowva;
    f->fixes = on;
    f->re4cull = re4c;
    if (re4c) {
        const char *cs = vkb_srv_env("VKBRIDGE_RE4_CULL_CS"), *fs = vkb_srv_env("VKBRIDGE_RE4_CULL_FS");
        f->re4cull_ncs = hash_list(cs && *cs ? cs : VKB_RE4CULL_CS_DEFAULT, f->re4cull_cs, 8);
        f->re4cull_nfs = hash_list(fs && *fs ? fs : VKB_RE4CULL_FS_DEFAULT, f->re4cull_fs, 8);
        VKB_INFO("device %u: re4cull on (VKBRIDGE_RE4_CULL_ALL=%d, DIAG): %s; %u module hash(es) listed", t->id, re4c,
                 re4c == VKB_RE4CULL_KEEP_ALL ? "RE4's draw compaction keeps every record (frustum + occlusion culling undone)"
                                              : "RE4's occlusion boxes mark their objects visible whatever the depth test (occlusion undone)",
                 re4c == VKB_RE4CULL_KEEP_ALL ? f->re4cull_ncs : f->re4cull_nfs);
    }
    f->pervertex_fold = pv_fold;
    f->ycbcr_swap = ycs;
    f->shl = shl;
    f->wginit = wginit;
    f->wgzero = wgz;
    f->wlsguard = wls;
    f->remat = rmt;
    {
        f->rssbo = rss;
        f->livesamples = lsm;
        if (lsm)
            VKB_INFO("device %u: live samples on (VKBRIDGE_SPV_LIVE_SAMPLES): in fragment shaders a texture picked by data is read by live "
                     "pixels only", t->id);
        const char *lo = lsm ? vkb_srv_env("VKBRIDGE_SPV_LIVE_SAMPLES_ONLY") : NULL;
        if (lo && *lo) {
            if (!strcmp(lo, "re4")) {
                f->ls_only = ls_re4, f->ls_only_n = sizeof(ls_re4) / sizeof(ls_re4[0]);
            } else { /* one list for the server: the first device's value is kept (a preset is per game; one game per server) */
                static pthread_mutex_t ls_lk = PTHREAD_MUTEX_INITIALIZER;
                static unsigned ls_n;
                static int ls_parsed;
                pthread_mutex_lock(&ls_lk);
                if (!ls_parsed) {
                    for (const char *e = lo; *e && ls_n < LS_ONLY_MAX;) {
                        while (*e == ',' || *e == ' ' || *e == ';') e++;
                        if (!strncmp(e, "h-", 2)) e += 2;
                        char *end = NULL;
                        unsigned long long v = strtoull(e, &end, 16);
                        if (!end || end == e) break;
                        if (v) ls_only_tab[ls_n++] = v;
                        e = end;
                    }
                    ls_parsed = 1;
                }
                pthread_mutex_unlock(&ls_lk);
                f->ls_only = ls_only_tab, f->ls_only_n = ls_n;
            }
            VKB_INFO("device %u: live samples only on %u listed module(s) (VKBRIDGE_SPV_LIVE_SAMPLES_ONLY=%s%s)", t->id, f->ls_only_n,
                     strlen(lo) > 40 ? "<list>" : lo, f->ls_only_n ? "" : ": none taken, the pass changes nothing");
        }
        f->rimage = rim;
        if (rim)
            VKB_INFO("device %u: robust image on (VKBRIDGE_SPV_ROBUST_IMAGE=%s): an image or texel-buffer read (texel fetch, image load) past "
                     "its size gives 0 (robustImageAccess2's rule, done in the shader)%s; writes are left as they are", t->id, ri_env,
                     rim == 2 ? "; compute shaders only" : rim == 3 ? "; graphics shaders only" : "");
        f->hclamp = hcl;
        if (hcl)
            VKB_INFO("device %u: heap clamp on (VKBRIDGE_SPV_HEAP_CLAMP): bindless indices clamped to the largest variable-count "
                     "descriptor count of this device's set layouts", t->id);
        if (f->rssbo)
            VKB_INFO("device %u: robust ssbo on (VKBRIDGE_SPV_ROBUST_SSBO): a storage-buffer read past its descriptor's range "
                     "gives 0 (robustBufferAccess2's rule, done in the shader)", t->id);
    }
    f->inl = inl;
    f->primid = pid;
    f->uhalf = uhalf;
    f->uhalf_imitate = uhalf_imi;
    f->w3sel = w3sel;
    f->sprm = sprm;
    f->sprm_unconfirmed = sprm_unc;
    { const char *wa = vkb_srv_env("VKBRIDGE_W3_SELARR_ARRAYS"); f->w3sel_parts = VKB_SELARR_DERIV | (wa && *wa && strcmp(wa, "0") ? VKB_SELARR_ARRAYS : 0); }
    f->tesslvl = tlc;
    f->shm = shm;
    f->shm_dump = shm_dump;
    f->dump_max = max_env && *max_env ? strtoul(max_env, NULL, 10) : 1024;
    f->wave32 = w32;
    f->wave32_audit = w32_audit;
    f->shared_limit = p.limits.maxComputeSharedMemorySize;
    f->hw_subgroup = sgp.subgroupSize;
    f->shm_only = shm && only_env && *only_env ? strdup(only_env) : NULL;
    if (f->shm_only) {
        for (const char *q = f->shm_only; *q;) {
            while (*q == ',' || *q == ' ') q++;
            size_t n = strcspn(q, ", ");
            if (n == 8 && !strncasecmp(q, "lockstep", 8)) f->shm_only_lock = 1;
            q += n;
        }
    }
    f->shm_skip = (shm || lock_auto) && skip_env && *skip_env ? strdup(skip_env) : NULL;
    const char *lock_env = vkb_srv_env("VKBRIDGE_SHARED_BARRIER_LOCKSTEP");
    f->shm_lockstep = shm >= 2 && lock_env && *lock_env && strcmp(lock_env, "0") && strcmp(lock_env, "auto") ? strdup(lock_env) : NULL;
    f->lock_auto = lock_auto;
    f->subst = subst;
    f->nmsenc = nmsenc;
    f->dev_id = t->id;
    pthread_mutex_init(&f->lock, NULL);
    vkb_dispatch *dt = &t->dt;
    f->create_module = dt->vkCreateShaderModule;
    f->create_gfx = dt->vkCreateGraphicsPipelines;
    f->create_compute = dt->vkCreateComputePipelines;
    if (spv) {
        dt->vkCreateShaderModule = fx_CreateShaderModule;
        dt->vkCreateGraphicsPipelines = fx_CreateGraphicsPipelines;
        dt->vkCreateComputePipelines = fx_CreateComputePipelines;
    }
    f->create_sampler = dt->vkCreateSampler;
    f->destroy_sampler = dt->vkDestroySampler;
    f->create_dsl = dt->vkCreateDescriptorSetLayout;
    f->destroy_dsl = dt->vkDestroyDescriptorSetLayout;
    f->create_pl = dt->vkCreatePipelineLayout;
    f->destroy_pl = dt->vkDestroyPipelineLayout;
    dt->vkCreateSampler = fx_CreateSampler;
    dt->vkDestroySampler = fx_DestroySampler;
    dt->vkCreateDescriptorSetLayout = fx_CreateDescriptorSetLayout;
    dt->vkDestroyDescriptorSetLayout = fx_DestroyDescriptorSetLayout;
    dt->vkCreatePipelineLayout = fx_CreatePipelineLayout;
    dt->vkDestroyPipelineLayout = fx_DestroyPipelineLayout;
    t->spvfix = f;
    if (!spv && !ycs && !(yc_env && *yc_env)) return; /* only counting: nothing to say */
    /* wg_zero last: the line up to shm_barrier reads as it did before PR #36 (tests and log readers match it) */
    VKB_INFO("device %u: Mali SPIR-V fixes %s, YCbCr compute samplers %s%s, shl_barrier %s%s%s, wg_zero %s%s", t->id,
             on ? "on" : "off", ycs ? "swapped" : "kept", yc_env && *yc_env ? " (VKBRIDGE_YCBCR_SWAP)" : "", shl ? "on" : "off",
             shl_env && *shl_env ? " (VKBRIDGE_SHL_BARRIER)" : "", shm == 2   ? ", shm_barrier on, level 2 (VKBRIDGE_SHARED_BARRIER)"
             : shm ? ", shm_barrier on (VKBRIDGE_SHARED_BARRIER)"
                   : "", wgz ? "on" : "off", wgz_env && *wgz_env ? " (VKBRIDGE_WG_ZERO)" : "");
    if (f->shm_only || f->shm_skip)
        VKB_INFO("device %u: shm_barrier only for %s%s%s%s%s", t->id, f->shm_only ? "VKBRIDGE_SHARED_BARRIER_ONLY=" : "",
                 f->shm_only ? f->shm_only : "",
                 f->shm_only_lock ? (f->shm_lockstep ? " (lockstep: the modules the lockstep rewrite takes)"
                                                     : " (lockstep: none, VKBRIDGE_SHARED_BARRIER_LOCKSTEP is off)")
                                  : "",
                 f->shm_skip ? ", not for VKBRIDGE_SHARED_BARRIER_SKIP=" : "", f->shm_skip ? f->shm_skip : "");
    if (f->shm_lockstep) VKB_INFO("device %u: shm_barrier lockstep loops for VKBRIDGE_SHARED_BARRIER_LOCKSTEP=%s", t->id, f->shm_lockstep);
    if (f->lock_auto) VKB_INFO("device %u: lockstep auto on: compute modules whose strided loops pass the past-the-end proof get a group-wide trip count and level 2 barriers (VKBRIDGE_SHARED_BARRIER_LOCKSTEP=auto; unset or 0 = off)", t->id);
    if (wls)
        VKB_INFO("device %u: wls_guard %s%s: Workgroup array indices that are not provably in range bounded (UMin, the array padded by one "
                 "element; %u bytes of shared memory)", t->id, wls == 2 ? "audit (counted and logged, no module changed)" : "on",
                 wls_env && *wls_env ? " (VKBRIDGE_WLS_GUARD)" : wls_learned ? " (learned from this game's GPU faults)" : "", p.limits.maxComputeSharedMemorySize);
    if (subst) VKB_INFO("device %u: SPIR-V subst on (VKBRIDGE_SPIRV_SUBST): modules named in spv-subst/ replaced", t->id);
    if (nmsenc) VKB_INFO("device %u: NMS encoder fix on: No Man's Sky's 5 BC encoder modules unrolled when the game makes them (same output; VKBRIDGE_NMSENC=0: off)", t->id);
    if (w32)
        VKB_INFO("device %u: wave32 on (VKBRIDGE_WAVE32%s): compute shaders that count on 32-lane subgroups get them emulated "
                 "(this GPU's are %u wide, %u bytes of shared memory)", t->id, w32_force ? "=force" : "", sgp.subgroupSize, f->shared_limit);
    if (w32_audit)
        VKB_INFO("device %u: wave32 audit on (VKBRIDGE_WAVE32=audit): compute modules that may count on a subgroup size are listed with "
                 "their subgroup operations; none is changed (this GPU's are %u wide)", t->id, sgp.subgroupSize);
}

void vkb_spvfix_device_destroy(vkb_srv_table *t)
{
    vkb_spvfix *f = t->spvfix;
    if (!f) return;
    if (f->wlsguard && (f->wls_modules || f->wls_left || f->wls_skipped))
        VKB_INFO("device %u: wls_guard totals: %lu module(s) %s, %lu Workgroup array accesses bounded, %lu skipped as provably in range, "
                 "%lu variable(s) padded, %lu module(s) left (first 256 modules counted)", t->id, f->wls_modules,
                 f->wlsguard == 2 ? "would be changed (audit)" : "changed", f->wls_bounded, f->wls_skipped, f->wls_padded, f->wls_left);
    if (f->rimage)
        VKB_INFO("device %u: robust image totals (VKBRIDGE_SPV_ROBUST_IMAGE): %lu module(s) changed, %lu reads guarded, %lu image reads left "
                 "(offset operand / coordinate shape), %lu module(s) left out by the stage choice", t->id, f->rimage_modules, f->rimage_reads,
                 f->rimage_left, f->rimage_stage_skipped);
    if (f->re4cull)
        VKB_INFO("device %u: re4cull totals (VKBRIDGE_RE4_CULL_ALL=%d): %lu listed module(s) changed, %lu listed module(s) left", t->id,
                 f->re4cull, f->re4cull_done, f->re4cull_left);
    if (f->livesamples && f->ls_only)
        VKB_INFO("device %u: live samples totals (VKBRIDGE_SPV_LIVE_SAMPLES_ONLY, %u listed): %lu module(s) changed, %lu module(s) left out by "
                 "the list", t->id, f->ls_only_n, f->ls_modules, f->ls_skipped);
    t->dt.vkCreateShaderModule = f->create_module;
    t->dt.vkCreateGraphicsPipelines = f->create_gfx;
    t->dt.vkCreateComputePipelines = f->create_compute;
    t->dt.vkCreateSampler = f->create_sampler;
    t->dt.vkDestroySampler = f->destroy_sampler;
    t->dt.vkCreateDescriptorSetLayout = f->create_dsl;
    t->dt.vkDestroyDescriptorSetLayout = f->destroy_dsl;
    t->dt.vkCreatePipelineLayout = f->create_pl;
    t->dt.vkDestroyPipelineLayout = f->destroy_pl;
    if (f->plain) t->real.vkDestroySampler(t->device, f->plain, NULL);
    if (f->patched) VKB_INFO("device %u: SPIR-V fix changed %lu composites", t->id, f->patched);
    if (f->shl)
        VKB_INFO("device %u: shl_barrier: %lu of %lu module(s) rewritten, %lu barrier(s)", t->id, f->shl_modules, f->shl_seen,
                 f->shl_barriers);
    if (f->shm)
        VKB_INFO("device %u: shm_barrier: %lu of %lu module(s) rewritten, %lu control and %lu memory barrier(s); %lu compute "
                 "module(s) with shared memory, %lu of them with subgroup operations (%lu adapt to the subgroup size), %lu with only "
                 "BroadcastFirst/Elect (any size); level %d: %lu control barrier(s) inside uniform constructs, %lu of %lu construct(s) "
                 "uniform%s",
                 t->id, f->shm_modules, f->shm_seen, f->shm_control, f->shm_memory, f->shm_shared, f->shm_subgroup, f->shm_adapts,
                 f->shm_anysize, f->shm, f->shm_inside, f->shm_uniform, f->shm_constructs,
                 f->shm_dump ? " (saved to shm-spirv/)" : "");
    if (f->wave32)
        VKB_INFO("device %u: wave32: %lu of %lu compute module(s) emulated at 32 lanes, %lu subgroup operation(s), %lu barrier(s); "
                 "%lu count on a subgroup size, %lu adapt to it, %lu only BroadcastFirst/Elect; %lu left as they were%s",
                 t->id, f->w32_modules, f->w32_seen, f->w32_ops, f->w32_barriers, f->w32_fixed, f->w32_adapts, f->w32_anysize,
                 f->w32_left, f->shm_dump ? " (saved to shm-spirv/)" : "");
    if (f->wave32_audit)
        VKB_INFO("device %u: wave32 audit: %lu compute module(s) may count on a subgroup size: wave32 would emulate %lu, leave %lu; %lu "
                 "with subgroup operations where the workgroup may not be together", t->id, f->w32a_seen, f->w32a_would, f->w32a_left,
                 f->w32a_apart);
    if (f->shm_lockstep)
        VKB_INFO("device %u: shm_barrier: lockstep: %lu module(s), %lu loop(s) given a uniform trip count", t->id, f->shm_lock_modules,
                 f->shm_lock_loops);
    if (f->lock_auto)
        VKB_INFO("device %u: lockstep auto: %lu module(s) rewritten, %lu loop(s) of the shape left as they are (not proven safe)", t->id,
                 f->lock_auto_modules, f->lock_auto_rejected);
    if (f->shm_filtered)
        VKB_INFO("device %u: shm_barrier: %lu module(s) left as they were by VKBRIDGE_SHARED_BARRIER_ONLY/_SKIP", t->id, f->shm_filtered);
    if (f->subst) VKB_INFO("device %u: SPIR-V subst: %lu module(s) replaced", t->id, f->subst_n);
    if (f->shm_dump && f->shm_saved > f->dump_max)
        VKB_INFO("device %u: shm-spirv/: %lu module(s) saved, %lu more not (VKBRIDGE_SHARED_BARRIER_DUMP_MAX=%lu)", t->id, f->dump_max,
                 f->shm_saved - f->dump_max, f->dump_max);
    vkb_lowva_destroy(f->lowva);
    for (int i = 0; i < KEEP; i++) vkb_code_unref(f->kept[i].code);
    free(f->shm_only);
    free(f->shm_skip);
    free(f->shm_lockstep);
    pthread_mutex_destroy(&f->lock);
    free(f);
    t->spvfix = NULL;
}
