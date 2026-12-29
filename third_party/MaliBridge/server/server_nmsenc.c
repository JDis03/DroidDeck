/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * No Man's Sky's runtime BC texture encoders, made fast on Mali with the same output.
 *
 * NMS compresses the textures it generates (planets, materials) on the GPU with fragment shaders of its own
 * (SHADERS/CODE/BIN/PC/GENMIPMAP_FRAG_COMPRESSBC{1,3,4,5,7}_0.SPV in NMSARC.Shaders.pak): one 4x4 block per pixel, a
 * mode/partition search over private arrays indexed by loop counters. Mali keeps such arrays on the per-thread stack (malioc,
 * Mali-G720: BC7 3024 bytes, load/store bound, 6470 cycles on the longest path), so one 512x1024 encode draw took 0.6-1.9 s,
 * a world load held the GPU for 30-60 s in one submission, and NMS's own watchdog ended the game with a 'HANG' crash ID
 * (a G615 player's 0.5.7 log; reproduced on our Mali-G720 tablet with the same r44p1 driver build). Turning the
 * texture compression off (GcDebugOptions) ends the hang but needs ~6 GB more memory.
 *
 * The fix: those 5 modules, recognised by the hash of the game's own bytes (FNV-1a, vkb_spv_code_hash, before any rewrite of
 * ours), are rewritten before the other SPIR-V fixes into an unrolled form (nmsenc_xform.cpp: every constant-trip loop unrolled,
 * the BC7 partition table as selects, scalar replacement; SPIRV-Tools' optimizer), so the arrays live in registers. The
 * output is the same: the rewritten modules give byte-identical blocks to NMS's on lavapipe (16384 blocks per encoder, every BC7
 * mode and 49/34 partitions NMS's search picks), and the rewrite is checked here against the hash of that proven module: a
 * different result (another SPIRV-Tools, another game build) is not used, and the game keeps its own module (logged once).
 * Measured (Mali-G720 tablet, NMS world load): encode draws 512x1024 0.6 s -> 20 ms, the longest submission 57 s -> 4.5 s,
 * NMS reached its world at 30-35 fps (the 4 modules then in use: BC1/4/5/7). malioc (load/store cycles, longest path, G615 /
 * G720 / G925): BC7 6340 -> 1410 / 6470 -> 1670, BC5 1990 -> 398, BC4 962 -> 165, BC3 1180 -> 429, BC1 541 -> 261.
 *
 * On Arm GPUs (VKBRIDGE_NMSENC=1 asks for it on any GPU, =0 turns it off). The rewrite runs once per module and device
 * (0.2-0.4 s each on a desktop CPU; 0.9-5.7 s each on a Mali-G720 tablet before the pass list was trimmed), then from <pipeline cache dir>/nmsenc/<in hash>.spv (checked against the proven hash on
 * every read). No game code ships with the bridge: the modules are made from the game's own on the device.
 * Logged: one line per module replaced (hash, bytes in -> out, cache or made in N ms); a refused rewrite with the reason.
 * Test switch (host/nmsenc_test.sh): VKBRIDGE_NMSENC_EXTRA=<in hash>:<out hash>[:<fused hash>][,...] adds modules to the table (any
 * size; a fused hash makes it a BC7-shaped encoder for C2a).
 *
 * C2a (VKBRIDGE_NMSENC_FUSE=1, off by default until the device gate): the unrolled module is
 * also linked with our own transcoder library for that family (BC7 -> ASTC: spv_bc7_mbtx_lib, bc_decode.comp's BC_FAST path) into
 * a 'fused twin' whose draw writes the native block instead of the BC one (nmsenc_xform.cpp vkb_nmsenc_fuse; no optimizer after
 * the link). Kept only when its hash is the proven fused module's (host/nmsenc_test.sh steps 6-9: its blocks at both qualities =
 * the encoder's BC blocks through the shipped compute transcoder, byte for byte on lavapipe); cached as nmsenc/<in>.fused.spv.
 * Logged once per encoder: made in N ms / from the cache, or why there is no fused twin.
 */
#define _GNU_SOURCE
#include "server_nmsenc.h"
#include "server_errata.h"
#include "vkb_server.h"
#include "nmsenc_xform.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint64_t in, out; /* FNV-1a of NMS's module, of the proven rewrite */
    size_t in_bytes, out_bytes;
    const char *name;
    uint64_t fused; /* C2a: FNV-1a of the proven fused twin (0: none for this family yet) */
    const char *fam; /* the family of our transcoder library (vkb_bcn_mbtx_lib) */
    unsigned out_words; /* the encoder's output: uvec4 (16-byte blocks) or uvec2 */
} nms_enc;

#define N_EXTRA 4
static nms_enc encoders[5 + N_EXTRA] = {
    {0x47fe747ba46c6302ull, 0xc5854394585c6857ull, 106572, 169920, "BC1", 0, "BC1", 2},
    {0x2c94257ed0634093ull, 0x42051530ed0e6adeull, 81612, 197692, "BC3", 0, "BC3", 4},
    {0x4bc8832e4c467131ull, 0x75fed556e3e8af11ull, 35376, 151164, "BC4", 0, "BC4", 2},
    {0x67472e46fd2187f7ull, 0x375b7d905dfc367cull, 67100, 300000, "BC5", 0, "BC5", 4},
    {0xa24c23a691d2b34full, 0x31f78725f91f4624ull, 97860, 314788, "BC7", 0x058768c174cd2f33ull, "BC7", 4},
};
static size_t N_ENC = 5;
static pthread_once_t extra_once = PTHREAD_ONCE_INIT;

static void extra_init(void)
{
    const char *e = vkb_srv_env("VKBRIDGE_NMSENC_EXTRA");
    while (e && *e && N_ENC < 5 + N_EXTRA) {
        unsigned long long in, out, fused = 0;
        int n = 0, m = 0;
        if (sscanf(e, "%llx:%llx%n", &in, &out, &n) != 2) break;
        e += n;
        if (*e == ':' && sscanf(e, ":%llx%n", &fused, &m) == 1) e += m;
        encoders[N_ENC++] = (nms_enc){in, out, 0, 0, "test", fused, "BC7", 4};
        while (*e == ',' || *e == ' ') e++;
    }
}

/* per process: the rewritten code of each encoder once made (shared by every device), or a refusal. One lock per encoder: the
 * rewrite runs under it on the creating thread (before the crash guard's timed driver call), and two encoders made on two threads
 * are rewritten at the same time, so no create waits for another encoder's rewrite. */
static pthread_mutex_t locks[5 + 4] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
                                       PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
                                       PTHREAD_MUTEX_INITIALIZER};
static uint32_t *made[5 + N_EXTRA];
static size_t made_bytes[5 + N_EXTRA];
static int refused[5 + N_EXTRA];
static unsigned long replaced[5 + N_EXTRA];
static uint32_t *fused[5 + N_EXTRA]; /* C2a: the fused twin once made, or a refusal */
static size_t fused_bytes[5 + N_EXTRA];
static int fused_refused[5 + N_EXTRA];

int vkb_nmsenc_fuse_wanted(void)
{
    const char *e = vkb_srv_env("VKBRIDGE_NMSENC_FUSE");
    return e && *e && strcmp(e, "0") != 0;
}

int vkb_nmsenc_wanted(uint32_t vendor)
{
    const char *e = vkb_srv_env("VKBRIDGE_NMSENC");
    if (e && *e) return strcmp(e, "0") != 0;
    return vendor == 0x13B5;
}

/* <cache>/nmsenc/<in><suffix>.spv when it is the proven module (want_hash, want_bytes when known) */
static uint32_t *cache_read(const nms_enc *n, const char *suffix, uint64_t want_hash, size_t want_bytes, size_t *bytes)
{
    const char *dir = vkb_pcache_dir();
    if (!dir) return NULL;
    char p[700];
    snprintf(p, sizeof(p), "%s/nmsenc/%016llx%s.spv", dir, (unsigned long long)n->in, suffix);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    size_t cap = want_bytes ? want_bytes + 4 : (8u << 20);
    uint32_t *c = malloc(cap);
    size_t got = c ? fread(c, 1, cap, f) : 0;
    fclose(f);
    if (!got || got == cap || (want_bytes && got != want_bytes) || vkb_spv_code_hash(c, got) != want_hash) { /* not the proven module: made again */
        free(c);
        unlink(p);
        return NULL;
    }
    *bytes = got;
    return c;
}

static void cache_write(const nms_enc *n, const char *suffix, const uint32_t *c, size_t bytes)
{
    const char *dir = vkb_pcache_dir();
    if (!dir) return;
    char p[700], t[720];
    snprintf(p, sizeof(p), "%s/nmsenc", dir);
    if (mkdir(p, 0700) != 0 && errno != EEXIST) return;
    snprintf(p, sizeof(p), "%s/nmsenc/%016llx%s.spv", dir, (unsigned long long)n->in, suffix);
    snprintf(t, sizeof(t), "%s.%d.tmp", p, (int)getpid());
    FILE *f = fopen(t, "wb");
    if (!f) return;
    int ok = fwrite(c, 1, bytes, f) == bytes;
    ok &= fclose(f) == 0;
    if (!ok || rename(t, p) != 0) unlink(t);
}

/* C2a: encoder i's fused twin from the cache or made from its unrolled module (under locks[i]); one line either way */
static void make_fused(unsigned dev, size_t i)
{
    const nms_enc *n = &encoders[i];
    size_t lb = 0;
    const uint32_t *lib = vkb_bcn_mbtx_lib(n->fam, &lb);
    if (!lib) { /* no library for this family yet (BC7 first): nothing to say */
        fused_refused[i] = 1;
        return;
    }
    char err[256] = "";
    if ((fused[i] = cache_read(n, ".fused", n->fused, 0, &fused_bytes[i]))) {
        VKB_INFO("NMS encoder fix: device %u: %s encoder %016llx fused with our %s -> ASTC transcoder (%zu bytes, %016llx; from the cache)", dev,
                 n->name, (unsigned long long)n->in, n->fam, fused_bytes[i], (unsigned long long)n->fused);
        return;
    }
    struct timespec a, z;
    clock_gettime(CLOCK_MONOTONIC, &a);
    uint32_t *o = NULL;
    size_t ob = 0;
    int r = vkb_nmsenc_fuse(made[i], made_bytes[i], lib, lb, n->out_words, &o, &ob, err, sizeof(err));
    clock_gettime(CLOCK_MONOTONIC, &z);
    double ms = (z.tv_sec - a.tv_sec) * 1e3 + (z.tv_nsec - a.tv_nsec) / 1e6;
    if (r != 0) {
        VKB_WARN("NMS encoder fix: %s encoder %016llx: no fused twin: the link failed (%s)", n->name, (unsigned long long)n->in, err);
        fused_refused[i] = 1;
    } else if (vkb_spv_code_hash(o, ob) != n->fused) {
        VKB_WARN("NMS encoder fix: %s encoder %016llx: no fused twin: the fused module (%zu bytes, %016llx) is not the proven fused module (%016llx)",
                 n->name, (unsigned long long)n->in, ob, (unsigned long long)vkb_spv_code_hash(o, ob), (unsigned long long)n->fused);
        free(o);
        fused_refused[i] = 1;
    } else {
        fused[i] = o;
        fused_bytes[i] = ob;
        cache_write(n, ".fused", o, ob);
        VKB_INFO("NMS encoder fix: device %u: %s encoder %016llx fused with our %s -> ASTC transcoder (%zu bytes, %016llx; made in %.0f ms)", dev, n->name,
                 (unsigned long long)n->in, n->fam, ob, (unsigned long long)n->fused, ms);
    }
}

uint32_t *vkb_nmsenc_code(unsigned dev, const uint32_t *code, size_t size, size_t *out_size)
{
    if (size < 20) return NULL;
    pthread_once(&extra_once, extra_init);
    size_t i;
    for (i = 0; i < N_ENC; i++)
        if (!encoders[i].in_bytes || encoders[i].in_bytes == size) break;
    if (i == N_ENC) return NULL; /* the cheap test first: no NMS encoder has this size */
    uint64_t h = vkb_spv_code_hash(code, size);
    for (i = 0; i < N_ENC; i++)
        if (encoders[i].in == h && (!encoders[i].in_bytes || encoders[i].in_bytes == size)) break;
    if (i == N_ENC) return NULL;
    const nms_enc *n = &encoders[i];
    pthread_mutex_lock(&locks[i]);
    const char *how = "from the cache";
    double ms = 0;
    if (!made[i] && !refused[i]) {
        made[i] = cache_read(n, "", n->out, n->out_bytes, &made_bytes[i]);
        if (!made[i]) {
            struct timespec a, z;
            clock_gettime(CLOCK_MONOTONIC, &a);
            uint32_t *o = NULL;
            size_t ob = 0;
            char err[256] = "";
            int r = vkb_nmsenc_transform(code, size, &o, &ob, err, sizeof(err));
            clock_gettime(CLOCK_MONOTONIC, &z);
            ms = (z.tv_sec - a.tv_sec) * 1e3 + (z.tv_nsec - a.tv_nsec) / 1e6;
            if (r != 0) {
                VKB_WARN("NMS encoder fix: %s encoder %016llx kept as the game made it: the rewrite failed (%s)", n->name, (unsigned long long)n->in, err);
                refused[i] = 1;
            } else if ((n->out_bytes && ob != n->out_bytes) || vkb_spv_code_hash(o, ob) != n->out) {
                VKB_WARN("NMS encoder fix: %s encoder %016llx kept as the game made it: the rewrite (%zu bytes, %016llx) is not the proven "
                         "module (%zu bytes, %016llx)", n->name, (unsigned long long)n->in, ob, (unsigned long long)vkb_spv_code_hash(o, ob),
                         n->out_bytes, (unsigned long long)n->out);
                free(o);
                refused[i] = 1;
            } else {
                made[i] = o;
                made_bytes[i] = ob;
                cache_write(n, "", o, ob);
                how = "made";
            }
        }
    }
    uint32_t *res = NULL;
    if (made[i] && (res = malloc(made_bytes[i]))) {
        memcpy(res, made[i], made_bytes[i]);
        *out_size = made_bytes[i];
        if (!replaced[i]++) {
            if (ms > 0)
                VKB_INFO("NMS encoder fix: device %u: %s encoder %016llx (%zu bytes) replaced by its unrolled form (%zu bytes, %016llx, same output; made in %.0f ms)",
                         dev, n->name, (unsigned long long)n->in, size, made_bytes[i], (unsigned long long)n->out, ms);
            else
                VKB_INFO("NMS encoder fix: device %u: %s encoder %016llx (%zu bytes) replaced by its unrolled form (%zu bytes, %016llx, same output; %s)",
                         dev, n->name, (unsigned long long)n->in, size, made_bytes[i], (unsigned long long)n->out, how);
        }
    }
    if (made[i] && !fused[i] && !fused_refused[i] && vkb_nmsenc_fuse_wanted()) make_fused(dev, i);
    pthread_mutex_unlock(&locks[i]);
    return res;
}

int vkb_nmsenc_fused_index(unsigned dev, const uint32_t *code, size_t size)
{
    if (!vkb_nmsenc_fuse_wanted()) return -1;
    size_t i, ob = 0;
    for (i = 0; i < N_ENC; i++)
        if (!encoders[i].in_bytes || encoders[i].in_bytes == size) break;
    if (i == N_ENC) return -1; /* the cheap test first */
    uint32_t *o = vkb_nmsenc_code(dev, code, size, &ob); /* makes the rewrite and its twin if not made yet */
    if (!o) return -1;
    free(o);
    uint64_t h = vkb_spv_code_hash(code, size);
    for (i = 0; i < N_ENC; i++)
        if (encoders[i].in == h) {
            pthread_mutex_lock(&locks[i]);
            int ok = fused[i] != NULL;
            pthread_mutex_unlock(&locks[i]);
            return ok ? (int)i : -1;
        }
    return -1;
}

const uint32_t *vkb_nmsenc_fused_code(int idx, size_t *bytes)
{
    if (idx < 0 || (size_t)idx >= N_ENC) return NULL;
    pthread_mutex_lock(&locks[idx]);
    const uint32_t *c = fused[idx];
    *bytes = fused_bytes[idx];
    pthread_mutex_unlock(&locks[idx]);
    return c;
}
