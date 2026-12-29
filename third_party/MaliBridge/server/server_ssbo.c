/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * VKBRIDGE_SSBO_ALIGN: a lower minStorageBufferOffsetAlignment for the clients, where the driver was seen to honour it.
 *
 * Mali reports minStorageBufferOffsetAlignment 64. DXVK (dxvk_device.cpp determineShaderOptions, dxvk_shader_ir.cpp:
 * useTypedForRaw = a > 16, useTypedForStructured = a > 4, minStructureAlignment = a) then compiles every raw buffer and
 * every structured buffer whose stride is not a multiple of 64 as an R32 texel buffer: one 2-cycle texel fetch per dword
 * on Mali instead of merged storage-buffer loads (NieR's light culling: malioc LS 38 -> 27 with storage buffers). With 16
 * reported, raw buffers and structured buffers with stride % 16 == 0 stay storage buffers - and DXVK binds them at
 * slice offset + FirstElement * stride: multiples of 16 that need not be multiples of 64, which the driver's limit does
 * not allow. Once DXVK has compiled its shaders (at vkCreateDevice, from the limit) nothing can take that back, so the
 * lower value is reported only where the hardware was seen to honour such offsets: the startup probe ssbo_align
 * (server_probe.c) binds storage buffers at 16-, 32- and 48-byte (and 4-, 8-, 12-byte) offsets past a 256-byte boundary in
 * every way the bridge passes them on (a descriptor set write, an update template, a push descriptor, a dynamic offset),
 * with reads, writes, an atomic, the array length, nothing written outside the range and robust reads past it giving 0.
 * Descriptor offsets then reach the driver as the app gave them (no work on the frame path for correctness). Alternatives
 * were shader rebasing, aliased buffers and shadow copies.
 *
 * The switch, VKBRIDGE_SSBO_ALIGN=<auto|4|8|16|32> (0: off; the environment, <cache dir>/env or a game's preset):
 *   - auto (the app's 'Performance Plus' and the built-in rows of the games we tested): 16 for the engines known to take it,
 *     where the probe passed: DXVK, and vkd3d-proton builds that mark (engineVersion bit VKB_VKD3D_SHARE_MARK) that their raw
 *     buffers share the CBV storage-buffer set - an unmarked vkd3d-proton would need an 8th descriptor set for them and Mali
 *     offers 7 (its start hangs), so it keeps the driver's value, as every other engine (Zink, WineD3D, native games) does.
 *     A number applies to every engine of the process (testers only: an unmarked vkd3d-proton hangs with it).
 *     VKBRIDGE_SSBO_VKD3D_FITS=1 (a game's built-in row, 12-07): that game's root signatures fit Mali's 7 sets even with the
 *     raw buffers in a set of their own, so auto takes an unmarked vkd3d-proton too (Resident Evil Village: 16 from a preset
 *     file on the G925 tablet on an unmarked build, 12-06 s45; phones >= 14 GB run it unmarked). Alone it turns nothing on.
 *   - unset (the default): as auto when VKB_SSBO_DEFAULT_ON is 1, else off.
 *     0 or 64: the driver's value for every process.
 *   - off: nothing of this file is installed; the driver's value goes to the clients as before.
 *   - on: the clients' vkGetPhysicalDeviceProperties(2) answer max(asked, what the probe proved: 16, or 4 when its
 *     4-byte case passed too) where that is below the driver's value and the probe passed on this driver build; else the
 *     driver's value, and one line says why ("the ssbo_align probe has not run", "did not pass (fail: ...)"). Decided once
 *     per instance at its first query (a probe that ends later changes the next process, never a running one).
 *     The bridge's own users of the limit (BC emulation, polygon emulation) read the driver's.
 *   - with the lower value in force on a device: storage buffers the app binds at offsets the driver's value does not
 *     allow are counted (set writes, templates, push descriptors, dynamic offsets; and those not even aligned to ours):
 *     "ssbo align: device N: ... in the last 10 s" when the counts moved (at most every 10 s, only after such a bind) and
 *     "... over its life" at vkDestroyDevice. Counting is lock-free (atomics only on such a bind; template and layout
 *     records in a bounded lock-free table: a lookup that misses counts nothing).
 *
 * THE DEFAULT: unset everywhere, Performance Plus is ON from a game's first start, on every GPU, for DXVK and a
 * vkd3d-proton with the share mark (or a FITS row), CPU-bound games too: no earlier run, no counts. A stock vkd3d-proton (no share
 * mark) stays off: its raw buffers would need an 8th descriptor set and Mali offers 7 - the start hangs (DRG), a recorded problem. It comes off only
 * after a problem recorded with it on, and then only for the next OFF_STARTS starts; the start after them tries it again (never off
 * for good). The player's VKBRIDGE_SSBO_ALIGN (environment, <cache dir>/env, the game's preset) always wins, off and on, and so does a
 * built-in row (the exception rows are explicit offs: NieR:Automata on the Mali-G720, presets_builtin.inc). Per game and engine the
 * state is <cache dir>/perfplus/learned/<appid> ("-vkd3d" after it for vkd3d-proton), lines KEY=VALUE:
 *   driver=   the driver build of its last start with it on (vendor:device:version)
 *   state=    on | off
 *   pending=  1: the last start with it on has not shown FRAMES_SHOWN frames yet
 *   used=     1: it ran with it on here; 0: on, waiting for memory (below)
 *   ready=    0: waiting for a session with memory to spare (below); 1: not waiting
 *   off_left= starts it still stays off (0 with state=off: the next start tries it again)
 *   launch=   the last start it saw (DD_LAUNCH_ID, else the server's run)
 *   why=      the reason of the last change ("on by default", "frames shown", "tried again", "its last start with it showed no
 *             frames", "a GPU fault with it on", "a device lost with it on")
 * Recorded problems: a start with it on that showed no FRAMES_SHOWN frames (found at the game's next start: launches are told apart
 * by DD_LAUNCH_ID from droiddeck-game-env, so a start that hangs is caught at the very next try), and a GPU fault or device lost in a
 * process that runs with it. A fault in a start without it changes nothing. A new driver build: what is on stays on where its probe
 * passes, what is off stays off for its count.
 * THE MEMORY WAIT (vkd3d-proton, under ROOM_RAM_MB of RAM): the alignment is in vkd3d-proton's shader key, so turning it on (the first
 * start after this build, or a retry) throws its disk cache away and that launch builds every shader again: Lies of P took 4.4 GB
 * instead of 3.1 on a 12 GB tablet (12-08, bridge 2655a2e8). Nothing else covers that on an 8 GB phone (TEXLAZY defers DXVK textures,
 * the app's DX12 memory limit clamps descriptor heaps; neither is shader-compile memory), so there such a game waits (used=0 ready=0,
 * the driver's alignment) until a session of ROOM_WINDOWS perf windows with frames (5 min) never had less than ROOM_MB available
 * (ready=1; a tight moment before it is used takes that back), or a new driver build (its cache is thrown away anyway). DXVK keeps
 * both versions of a shader: it never waits.  12-09: under 10 GB (was 14 GB): 12 GB phones run it at once.
 * VKBRIDGE_PERFPLUS_LEARN=0 (env, <cache dir>/env, preset): on by default with no state kept (nothing turns it off).
 * Seams: VKBRIDGE_TEST_PERFPLUS_DRIVER=<text> (the driver's name in the file), VKBRIDGE_TEST_PERFPLUS_FRAMES=<n> (n perf
 * windows with frames at the device's creation).
 *
 * Test seams (host; the server's environment): VKBRIDGE_TEST_SSBO_DRIVER_ALIGN=64 - the driver's value as everything
 * above it sees it, the instance's own table included (lavapipe says 16: the clients get 64 with the switch off too, as on Mali); VKBRIDGE_TEST_SSBO_ALIGN_IMITATE=<g>
 * (server_probe.c) - the probe's binds land at the offset rounded down to g. host/ssbo16_test.sh.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ the switch and the seams */

/* 0: off or not a power of two in 4..256 */
static uint32_t parse_align(const char *v)
{
    if (!v || !*v) return 0;
    char *end = NULL;
    unsigned long a = strtoul(v, &end, 10);
    if (!end || *end || a < 4 || a > 256 || (a & (a - 1))) return 0;
    return (uint32_t)a;
}

uint32_t vkb_ssbo_test_driver_align(void)
{
    uint32_t a = parse_align(getenv("VKBRIDGE_TEST_SSBO_DRIVER_ALIGN"));
    return a;
}

uint32_t vkb_ssbo_driver_align(uint32_t real)
{
    uint32_t s = vkb_ssbo_test_driver_align();
    return s > real ? s : real;
}

/* Unset VKBRIDGE_SSBO_ALIGN: on from the first start (1) or
 * off (0). */
#define VKB_SSBO_DEFAULT_ON 1
/* Starts it stays off after a recorded problem; the next one tries it again */
#define OFF_STARTS 2
#define FRAMES_SHOWN 60u      /* as the app's own undo (PerfPlusOffer.FRAMES_SHOWN) */
#define ROOM_MB 2048u         /* what one launch that builds every shader again may take (1.4 GB seen) and some */
#define ROOM_WINDOWS 30u      /* perf windows of 10 s */
#define ROOM_RAM_MB 10240u    /* vkd3d-proton waits below (8 GB phones); 12 GB and up do not */

/* The per-game state is kept (and a recorded problem turns it off for OFF_STARTS starts) unless VKBRIDGE_PERFPLUS_LEARN=0 */
static int keep_state(void)
{
    const char *v = vkb_srv_env("VKBRIDGE_PERFPLUS_LEARN");
    return !(v && !strcmp(v, "0"));
}

typedef struct pp_learned {
    char driver[64];
    int on, pending, used, ready, off_left;
    long pending_t; /* when pending was set (s since the epoch): a player's stop after it means no recorded problem */
    char launch[48]; /* the last start it saw (pending: the last with it on, that showed no frames yet) */
    char why[96];
} pp_learned;

static int learned_path(const char *appid, char *out, size_t cap, int make)
{
    const char *dir = vkb_pcache_dir();
    if (!dir) return 0;
    if (make) {
        snprintf(out, cap, "%s/perfplus", dir);
        if (mkdir(out, 0700) && errno != EEXIST) return 0;
        snprintf(out, cap, "%s/perfplus/learned", dir);
        if (mkdir(out, 0700) && errno != EEXIST) return 0;
    }
    return (size_t)snprintf(out, cap, "%s/perfplus/learned/%s", dir, appid) < cap;
}

/* 1: a file for this game (*l filled) */
static int learned_load(const char *appid, pp_learned *l)
{
    char path[800], line[200];
    memset(l, 0, sizeof(*l));
    l->used = l->ready = 1; /* a file without them: from before they were there */
    if (!learned_path(appid, path, sizeof(path), 0)) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "driver=", 7)) snprintf(l->driver, sizeof(l->driver), "%.63s", line + 7);
        else if (!strcmp(line, "state=on")) l->on = 1;
        else if (!strcmp(line, "pending=1")) l->pending = 1;
        else if (!strncmp(line, "pending_t=", 10)) l->pending_t = atol(line + 10);
        else if (!strcmp(line, "used=0")) l->used = 0;
        else if (!strcmp(line, "ready=0")) l->ready = 0;
        else if (!strncmp(line, "off_left=", 9)) l->off_left = atoi(line + 9) > 0 ? atoi(line + 9) : 0;
        else if (!strncmp(line, "launch=", 7)) snprintf(l->launch, sizeof(l->launch), "%.47s", line + 7);
        else if (!strncmp(line, "why=", 4)) snprintf(l->why, sizeof(l->why), "%.95s", line + 4);
    }
    fclose(f);
    return l->driver[0] != 0;
}

static pthread_mutex_t learned_lk = PTHREAD_MUTEX_INITIALIZER; /* held from a load to the save that goes with it */

/* why: the reason of this change (NULL: the one kept in l) */
static int learned_save(const char *name, const pp_learned *l, const char *why)
{
    if (!why) why = l->why;
    char path[800], tmp[820];
    if (!learned_path(name, path, sizeof(path), 1)) return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return 0;
    int w = fprintf(f, "driver=%s\nstate=%s\npending=%d\npending_t=%ld\nused=%d\nready=%d\noff_left=%d\nlaunch=%s\nwhy=%s\n", l->driver,
                    l->on ? "on" : "off", l->pending, l->pending ? l->pending_t : 0L, l->used, l->ready, l->off_left, l->launch, why) > 0;
    int ok = !fclose(f) && w && !rename(tmp, path);
    if (!ok) unlink(tmp);
    return ok;
}

enum { PP_FRAMES, PP_FAULT, PP_READY, PP_TIGHT, PP_ARM };

typedef struct pp_job {
    char name[40], why[96];
    int op;
} pp_job;

static void *pp_job_main(void *arg)
{
    pp_job *j = arg;
    pp_learned l;
    int ok = 1, said = 0;
    pthread_mutex_lock(&learned_lk);
    if (learned_load(j->name, &l) && l.on) { /* an off start's own count is kept, whatever comes after it */
        if (j->op == PP_ARM) { /* its first presentable image: from here a start without frames is a recorded problem */
            if (!l.pending) {
                l.pending = 1;
                l.pending_t = (long)time(NULL);
                ok = learned_save(j->name, &l, NULL);
            }
        } else if (j->op == PP_READY || j->op == PP_TIGHT) {
            if (!l.used && l.ready != (j->op == PP_READY)) {
                l.ready = j->op == PP_READY;
                ok = learned_save(j->name, &l, j->why);
                if (ok) VKB_INFO("performance plus: steam%s %s", j->name, j->why);
            }
        } else {
            l.pending = 0;
            if (j->op == PP_FAULT) l.on = 0, l.off_left = OFF_STARTS;
            ok = learned_save(j->name, &l, j->why);
            said = ok && j->op == PP_FAULT;
        }
    }
    pthread_mutex_unlock(&learned_lk);
    if (!ok) VKB_WARN("performance plus: steam%s: the state (%s) could not be saved", j->name, j->why);
    else if (said)
        VKB_INFO("performance plus: steam%s off for %d starts (%s), then tried again (VKBRIDGE_SSBO_ALIGN=0: always off)", j->name, OFF_STARTS,
                 j->why);
    free(j);
    return NULL;
}

/* The file's work off the caller's thread (a fault line may come inside a driver call) */
static void pp_job_start(const char *name, int op, const char *why)
{
    pp_job *j = calloc(1, sizeof(*j));
    if (!j) return;
    snprintf(j->name, sizeof(j->name), "%s", name);
    snprintf(j->why, sizeof(j->why), "%s", why);
    j->op = op;
    pthread_attr_t a;
    pthread_t th;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &a, pp_job_main, j)) free(j);
    pthread_attr_destroy(&a);
}

/* Which launch of a game process pid belongs to: DD_LAUNCH_ID in its environment (a new one each time droiddeck-game-env starts a game;
 * what the game starts itself has it too), else this run of the server. */
void vkb_launch_id(int pid, char *out, size_t cap)
{
    static long run;
    if (!__atomic_load_n(&run, __ATOMIC_ACQUIRE)) {
        long none = 0;
        __atomic_compare_exchange_n(&run, &none, (long)time(NULL), 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    snprintf(out, cap, "run%d-%ld", (int)getpid(), __atomic_load_n(&run, __ATOMIC_ACQUIRE));
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/environ", pid);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char *v = NULL;
    size_t n = 0;
    while (getdelim(&v, &n, 0, f) > 0) {
        if (strncmp(v, "DD_LAUNCH_ID=", 13)) continue;
        size_t k = strspn(v + 13, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_.");
        if (k && k < 48 && !v[13 + k]) snprintf(out, cap, "%s", v + 13);
        break;
    }
    free(v);
    fclose(f);
}

static int is_auto(const char *v) { return v && !strcmp(v, "auto"); }

/* Asked server-wide (the environment, <cache dir>/env) or in any game's preset file: the probe runs then. Unset: it runs too
 * (a built-in row may ask for auto). */
int vkb_ssbo_wanted_anywhere(void)
{
    const char *g = vkb_srv_env_global("VKBRIDGE_SSBO_ALIGN");
    if (!g || !*g) return 1; /* the default, or a built-in row's auto */
    if (parse_align(g) || is_auto(g)) return 1;
    const char *dir = vkb_pcache_dir();
    if (!dir) return 0;
    char path[700];
    snprintf(path, sizeof(path), "%s/presets", dir);
    DIR *d = opendir(path);
    if (!d) return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 4, ".env")) continue;
        char f[1000];
        snprintf(f, sizeof(f), "%s/%s", path, e->d_name);
        FILE *fp = fopen(f, "r");
        if (!fp) continue;
        char line[256];
        while (!found && fgets(line, sizeof(line), fp)) {
            const char *k = "VKBRIDGE_SSBO_ALIGN=";
            if (strncmp(line, k, strlen(k))) continue;
            char *v = line + strlen(k);
            v[strcspn(v, "\r\n \t#")] = 0;
            found = parse_align(v) != 0 || is_auto(v);
        }
        fclose(fp);
    }
    closedir(d);
    return found;
}

/* ------------------------------------------------------------------ the instance: what the clients are shown */

typedef struct vkb_ssbo_inst {
    uint32_t asked;          /* VKBRIDGE_SSBO_ALIGN; 0: only the seam is installed */
    int dflt;                /* asked by the default (no switch), for the engine named in src */
    int learned;             /* asked only if this game was learned on this driver (checked at the first query) */
    int remembered;          /* used on this driver before and the probe has not run yet: taken as passed for 16 */
    int lstate;              /* atomic: 0 not checked, 1 learned on, 2 not (the driver's value, no line) */
    char src[160];           /* where it came from */
    PFN_vkGetPhysicalDeviceProperties seam_p1, p1;   /* beneath the seam, beneath the switch */
    PFN_vkGetPhysicalDeviceProperties2 seam_p2, p2;
    int latched;             /* atomic: 0 until the first query, then 1 + the probe's state then (-1, 0, 1) */
    uint32_t failed;         /* the probe's failed cases then */
    char why[VKB_SSBO_DETAIL];
    int told;                /* atomic: the line said */
    VkPhysicalDevice pd;     /* the last physical device it was lowered for, and the values (vkb_ssbo_device_init) */
    uint32_t drv, ours;
} vkb_ssbo_inst;

static vkb_ssbo_inst *inst_of(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->is_device) t = t->parent;
    return t ? t->ssbo_inst : NULL;
}

/* The driver's queries beneath the seam: the same for every instance (a server thread without a table calls them too) */
static PFN_vkGetPhysicalDeviceProperties seam_g1;
static PFN_vkGetPhysicalDeviceProperties2 seam_g2;

static VKAPI_ATTR void VKAPI_CALL seam_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p)
{
    vkb_ssbo_inst *s = inst_of();
    PFN_vkGetPhysicalDeviceProperties f = s && s->seam_p1 ? s->seam_p1 : __atomic_load_n(&seam_g1, __ATOMIC_ACQUIRE);
    if (!f) return;
    f(pd, p);
    p->limits.minStorageBufferOffsetAlignment = vkb_ssbo_driver_align((uint32_t)p->limits.minStorageBufferOffsetAlignment);
}

static VKAPI_ATTR void VKAPI_CALL seam_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p)
{
    vkb_ssbo_inst *s = inst_of();
    PFN_vkGetPhysicalDeviceProperties2 f = s && s->seam_p2 ? s->seam_p2 : __atomic_load_n(&seam_g2, __ATOMIC_ACQUIRE);
    if (!f) return;
    f(pd, p);
    VkPhysicalDeviceLimits *l = &p->properties.limits;
    l->minStorageBufferOffsetAlignment = vkb_ssbo_driver_align((uint32_t)l->minStorageBufferOffsetAlignment);
}

/* The value to report for a driver value drv: lower than drv, or 0 (keep drv; why says why) */
static uint32_t decide(vkb_srv_table *t, vkb_ssbo_inst *s, uint32_t drv)
{
    if (s->asked >= drv) return 0;
    int l = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
    if (!l) {
        /* the first query: the probe's state now holds for this instance */
        char detail[VKB_SSBO_DETAIL];
        uint32_t failed = 0;
        int st = vkb_probe_ssbo_align(&failed, detail, sizeof(detail));
        pthread_mutex_lock(&t->lock);
        if (!s->latched) {
            s->failed = failed;
            snprintf(s->why, sizeof(s->why), "%s", detail);
            __atomic_store_n(&s->latched, st + 2, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&t->lock);
        l = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
    }
    if (l != 3 && !(l == 2 && s->remembered)) return 0;
    uint32_t proved = l == 2 || (s->failed & VKB_SSBO_CASE_SET4) ? 16u : 4u;
    uint32_t v = s->asked > proved ? s->asked : proved;
    return v < drv ? v : 0;
}

static int learned_check(vkb_srv_table *t, vkb_ssbo_inst *s, const VkPhysicalDeviceProperties *p);

static void lower(vkb_srv_table *t, VkPhysicalDevice pd, VkPhysicalDeviceProperties *props)
{
    vkb_ssbo_inst *s = t->ssbo_inst;
    VkPhysicalDeviceLimits *l = &props->limits;
    if (s->learned && !learned_check(t, s, props)) return; /* not learned for this game on this driver: as unset, no line */
    uint32_t drv = (uint32_t)l->minStorageBufferOffsetAlignment;
    uint32_t v = decide(t, s, drv);
    if (v) {
        l->minStorageBufferOffsetAlignment = v;
        s->pd = pd, s->drv = drv;
        __atomic_store_n(&s->ours, v, __ATOMIC_RELEASE);
    }
    if (__atomic_exchange_n(&s->told, 1, __ATOMIC_ACQ_REL)) return;
    if (v)
    {
        if (s->dflt)
            VKB_INFO("ssbo align: minStorageBufferOffsetAlignment %u reported (the driver's %u; %s; the ssbo_align probe passed: %s): "
                     "raw and structured buffers stay storage buffers (VKBRIDGE_SSBO_ALIGN=0 turns it off)", v, drv, s->src, s->why);
        else
            VKB_INFO("ssbo align: minStorageBufferOffsetAlignment %u reported (the driver's %u; VKBRIDGE_SSBO_ALIGN=%u from %s; the ssbo_align "
                     "probe passed: %s): DXVK keeps raw and structured buffers as storage buffers",
                     v, drv, s->asked, s->src, s->why);
    }
    else if (s->asked >= drv)
        VKB_INFO("ssbo align: VKBRIDGE_SSBO_ALIGN=%u from %s: the driver's %u is not larger; nothing changed", s->asked, s->src, drv);
    else {
        int l2 = __atomic_load_n(&s->latched, __ATOMIC_ACQUIRE);
        char asked[96];
        if (s->dflt) snprintf(asked, sizeof(asked), "%u by default (%s)", s->asked, s->src);
        else snprintf(asked, sizeof(asked), "VKBRIDGE_SSBO_ALIGN=%u", s->asked);
        if (l2 == 3)
            VKB_WARN("ssbo align: %s asked, the driver's %u kept: the ssbo_align probe proved only 16-byte offsets (%s)",
                     asked, drv, s->why);
        else
            VKB_WARN("ssbo align: %s asked, the driver's %u kept: the ssbo_align probe %s (%s); it runs at the server's "
                     "start unless VKBRIDGE_SSBO_ALIGN=0 everywhere, and its result is kept per driver build",
                     asked, drv, l2 == 2 ? "has not run" : "did not pass", s->why);
    }
}

static VKAPI_ATTR void VKAPI_CALL ssbo_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->is_device) t = t->parent;
    if (!t || !t->ssbo_inst || !t->ssbo_inst->p1) return;
    t->ssbo_inst->p1(pd, p);
    lower(t, pd, p);
}

static VKAPI_ATTR void VKAPI_CALL ssbo_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->is_device) t = t->parent;
    if (!t || !t->ssbo_inst || !t->ssbo_inst->p2) return;
    t->ssbo_inst->p2(pd, p);
    lower(t, pd, &p->properties);
}

static vkb_ssbo_inst *inst_new(vkb_srv_table *t)
{
    if (!t->ssbo_inst) t->ssbo_inst = calloc(1, sizeof(vkb_ssbo_inst));
    return t->ssbo_inst;
}

/* Beneath every layer that answers the property queries (right after the driver's table is taken) */
void vkb_ssbo_seam_install(vkb_srv_table *t)
{
    if (!vkb_ssbo_test_driver_align()) return;
    vkb_ssbo_inst *s = inst_new(t);
    if (!s) return;
    /* in place of the driver's own (t->real): the layers that query it directly (the promotion's, the emulations') see it too */
    if (t->real.vkGetPhysicalDeviceProperties) {
        s->seam_p1 = t->real.vkGetPhysicalDeviceProperties;
        __atomic_store_n(&seam_g1, s->seam_p1, __ATOMIC_RELEASE);
        if (t->dt.vkGetPhysicalDeviceProperties == t->real.vkGetPhysicalDeviceProperties) t->dt.vkGetPhysicalDeviceProperties = seam_GetPhysicalDeviceProperties;
        t->real.vkGetPhysicalDeviceProperties = seam_GetPhysicalDeviceProperties;
    }
    if (t->real.vkGetPhysicalDeviceProperties2) {
        s->seam_p2 = t->real.vkGetPhysicalDeviceProperties2;
        __atomic_store_n(&seam_g2, s->seam_p2, __ATOMIC_RELEASE);
        if (t->dt.vkGetPhysicalDeviceProperties2 == t->real.vkGetPhysicalDeviceProperties2) t->dt.vkGetPhysicalDeviceProperties2 = seam_GetPhysicalDeviceProperties2;
        t->real.vkGetPhysicalDeviceProperties2 = seam_GetPhysicalDeviceProperties2;
    }
    VKB_INFO("ssbo align: the driver's minStorageBufferOffsetAlignment taken as at least %u (test seam VKBRIDGE_TEST_SSBO_DRIVER_ALIGN)",
             vkb_ssbo_test_driver_align());
}

/* ------------------------------------------------------------------ the Performance Plus counts (calibration)
 *
 * In every game process on DXVK or vkd3d-proton the bridge counts, for the log only (which games use the path Performance Plus
 * changes; the ask and the .seen file of the 12-05 offer are gone since it is on by default):
 *   - the R32_UINT texel buffer views the game makes: how DXVK (d3d11_view_srv.cpp / d3d11_view_uav.cpp) and vkd3d-proton serve
 *     raw and structured buffers - the buffers Performance Plus keeps as storage buffers - while the alignment is 64 (a typed
 *     R32_UINT buffer is counted too: the counter shows the game uses the path, not that it gains);
 *   - its perf windows (server_perf.c) with verdict GPU and gpu_busy >= OFFER_BUSY, or GPU-or-latency.
 * At >= OFFER_VIEWS views and >= OFFER_WINDOWS windows one line "uses the path it changes" (with the state of this process), once per
 * process; the counts again at each device's end. The same records carry a start's frames and faults to the per-game state.
 * Cost: one atomic per buffer view creation, one compare per perf window; nothing per frame. */
#define OFFER_VIEWS 16u
#define OFFER_WINDOWS 2u
#define OFFER_BUSY 80
#define OFFER_PROCS 32

typedef struct vkb_ssbo_offer {
    int pid;                /* under offer_lk; a slot is reused by the next process once its pid is another */
    char appid[24];
    const char *engine;
    uint32_t views, windows; /* atomic */
    uint32_t all_views;     /* atomic: every buffer view made (the counter's reach) */
    int reach_told;         /* atomic: the 'so far' line said */
    int written;            /* atomic: the file written (or, log only, the line said) */
    const char *state;      /* NULL: the offer (a file for the app); else log only, for calibration: "on now", "off by choice" */
    int learn;              /* on by default with its state kept: a fault with it on turns it off for OFF_STARTS starts */
    char driver[64];        /* the driver's name for the learned file (set at the first property query) */
    int learned_on;         /* this process runs with it on by default: frames clear pending; a fault turns it off */
    int wait;               /* on, waiting for memory: its windows with frames are looked at */
    int framed, undone;     /* atomic */
    int armed;              /* atomic: its first presentable image seen (pending from there) */
    char name[40];          /* the learned file's: the appid, and the engine when it is vkd3d-proton */
    int faulted;            /* atomic: a GPU fault or device lost of this process */
    uint64_t shown;         /* frames, under offer_lk */
    unsigned room, tight;   /* server_perf.c's thread only */
} vkb_ssbo_offer;

typedef struct vkb_ssbo_offer_dev {
    vkb_ssbo_offer *r;
    PFN_vkCreateBufferView create;
    VkDevice device;
} vkb_ssbo_offer_dev;

/* By device too: a caller on a thread without the device's table (a server thread) still reaches the layer beneath */
#define OFFER_DEVS 64
static vkb_ssbo_offer_dev *offer_devs[OFFER_DEVS]; /* atomic slots */

static vkb_ssbo_offer_dev *offer_dev_of(VkDevice device)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->ssbo_offer_dev && t->ssbo_offer_dev->device == device) return t->ssbo_offer_dev;
    for (int i = 0; i < OFFER_DEVS; i++) {
        vkb_ssbo_offer_dev *d = __atomic_load_n(&offer_devs[i], __ATOMIC_ACQUIRE);
        if (d && d->device == device) return d;
    }
    return NULL;
}

static vkb_ssbo_offer offers[OFFER_PROCS];
static pthread_mutex_t offer_lk = PTHREAD_MUTEX_INITIALIZER;

/* The counts either way (VACUOUS class: no line must not read as 'never counted'): once when the GPU gate is first met, and at
 * the device's end */
static void offer_reach(vkb_ssbo_offer *r, const char *when)
{
    uint32_t views = __atomic_load_n(&r->views, __ATOMIC_ACQUIRE), all = __atomic_load_n(&r->all_views, __ATOMIC_ACQUIRE);
    uint32_t win = __atomic_load_n(&r->windows, __ATOMIC_ACQUIRE);
    VKB_INFO("performance plus: steam%s counts %s: %u R32_UINT texel buffer views of %u buffer views, %u GPU-bound windows (%s, %s; "
             "the gate: %u views and %u windows)",
             r->appid, when, views, all, win, r->engine, r->state ? r->state : "not decided", OFFER_VIEWS, OFFER_WINDOWS);
}

static void offer_try(vkb_ssbo_offer *r)
{
    uint32_t views = __atomic_load_n(&r->views, __ATOMIC_ACQUIRE), win = __atomic_load_n(&r->windows, __ATOMIC_ACQUIRE);
    if (views < OFFER_VIEWS || win < OFFER_WINDOWS || __atomic_load_n(&r->written, __ATOMIC_ACQUIRE)) return;
    if (r->state) { /* Performance Plus decided for this process: the counts for calibration (which games use the path it changes) */
        if (__atomic_exchange_n(&r->written, 1, __ATOMIC_ACQ_REL)) return;
        VKB_INFO("performance plus: steam%s uses the path it changes (%s, %s, %u R32_UINT texel buffer views, %u GPU-bound windows); no offer",
                 r->appid, r->state, r->engine, views, win);
        return;
    }
    /* Not decided (no state: not a game of the default's engines): nothing to offer since Performance Plus is on by default;
     * the counts are logged at the device's end */
}

void vkb_ssbo_window(int pid, const char *verdict, int busy)
{
    int gpu = verdict && ((!strcmp(verdict, "GPU") && busy >= OFFER_BUSY) || !strcmp(verdict, "GPU-or-latency"));
    if (!gpu || pid <= 0) return;
    vkb_ssbo_offer *r = NULL;
    pthread_mutex_lock(&offer_lk);
    for (int i = 0; i < OFFER_PROCS && !r; i++)
        if (offers[i].pid == pid) r = &offers[i];
    pthread_mutex_unlock(&offer_lk);
    if (!r) return;
    if (__atomic_add_fetch(&r->windows, 1, __ATOMIC_ACQ_REL) >= OFFER_WINDOWS && !__atomic_exchange_n(&r->reach_told, 1, __ATOMIC_ACQ_REL))
        offer_reach(r, "so far (the GPU-bound windows reached)");
    offer_try(r);
}

/* At the instance's creation: a record for its process when its engine is DXVK or vkd3d-proton; state: what this process runs with
 * (NULL: nothing decided) */
static void offer_attach(vkb_srv_table *t, const char *state)
{
    const char *engine = t->dxvk ? "DXVK" : t->vkd3d_share ? "vkd3d-proton" : t->vkd3d ? "vkd3d-proton-unmarked" : NULL;
    if (!engine || !t->proc || t->proc->pid <= 0) return;
    char id[24];
    if (!vkb_preset_appid(t->proc, id, sizeof(id))) return;
    vkb_ssbo_offer *r = NULL;
    pthread_mutex_lock(&offer_lk);
    for (int i = 0; i < OFFER_PROCS && !r; i++)
        if (offers[i].pid == t->proc->pid) r = &offers[i];
    for (int i = 0; i < OFFER_PROCS && !r; i++)
        if (!offers[i].pid) r = &offers[i];
    if (!r) r = &offers[(unsigned)t->proc->pid % OFFER_PROCS]; /* full: the oldest process's record is likely gone */
    if (r->pid != t->proc->pid) {
        memset(r, 0, sizeof(*r));
        r->pid = t->proc->pid;
        snprintf(r->appid, sizeof(r->appid), "%s", id);
    }
    r->engine = engine;
    r->state = state;
    snprintf(r->name, sizeof(r->name), "%s%s", r->appid, t->dxvk ? "" : "-vkd3d");
    pthread_mutex_unlock(&offer_lk);
    t->ssbo_offer = r;
}

/* The first property query of an instance on by default: whether this start runs with it (the rules at the top of this file).
 * Returns 1 to go on with 16. */
/* <cache dir>/perfplus/user-stop: the app touches it when the player stops a session (SessionService); a stop at or after t */
static int user_stopped_after(long t)
{
    const char *dir = vkb_pcache_dir();
    char path[800];
    struct stat st;
    if (!dir || !t || (size_t)snprintf(path, sizeof(path), "%s/perfplus/user-stop", dir) >= sizeof(path) || stat(path, &st)) return 0;
    return (long)st.st_mtime >= t;
}

static int learned_check(vkb_srv_table *t, vkb_ssbo_inst *s, const VkPhysicalDeviceProperties *p)
{
    int st = __atomic_load_n(&s->lstate, __ATOMIC_ACQUIRE);
    if (st) return st == 1;
    vkb_ssbo_offer *r = t->ssbo_offer;
    char driver[64];
    const char *td = getenv("VKBRIDGE_TEST_PERFPLUS_DRIVER");
    if (td && *td) snprintf(driver, sizeof(driver), "%.63s", td);
    else snprintf(driver, sizeof(driver), "%x:%x:%x", p->vendorID, p->deviceID, p->driverVersion);
    int probe = vkb_probe_ssbo_align(NULL, NULL, 0);
    char launch[48] = "";
    pthread_mutex_lock(&t->lock);
    st = s->lstate;
    if (!st) {
        pthread_mutex_lock(&learned_lk);
        /* a game makes several instances (Lies of P: six) and may start helpers under its id: one start */
        pthread_mutex_lock(&offer_lk);
        int same = r && r->learned_on;
        if (r && !r->driver[0]) snprintf(r->driver, sizeof(r->driver), "%s", driver);
        pthread_mutex_unlock(&offer_lk);
        pp_learned l;
        st = 2;
        if (same) { /* this process runs with it already: its other instances do too */
            s->remembered = probe == 0;
            st = 1;
        } else if (r) {
            int have = learned_load(r->name, &l);
            int turning = !have; /* turned on in this start: vkd3d-proton builds its shaders again */
            if (!have) memset(&l, 0, sizeof(l)), l.on = 1;
            int here = have && !strcmp(l.driver, driver);
            vkb_launch_id(r->pid, launch, sizeof(launch));
            int fresh = !have || strcmp(l.launch, launch); /* a new start of this game, not a helper or another instance of it */
            const char *why = !have ? "on by default" : fresh ? "a start with it" : NULL;
            if (fresh && l.on && l.pending && user_stopped_after(l.pending_t)) { /* the player stopped it: not a problem */
                l.pending = 0;
                VKB_INFO("performance plus: steam%s: its last start was stopped by the player before it showed frames: not a problem",
                         r->name);
            }
            if (fresh && l.on && l.pending) { /* its last start with it on never showed frames: a recorded problem */
                l.on = l.pending = 0;
                l.off_left = OFF_STARTS;
                snprintf(l.why, sizeof(l.why), "its last start with it showed no frames");
                VKB_INFO("performance plus: steam%s off for %d starts (its last start with it showed no frames), then tried again "
                         "(VKBRIDGE_SSBO_ALIGN=0: always off)", r->name, OFF_STARTS);
            }
            if (!l.on && fresh && l.off_left > 0) { /* one of the starts it stays off for */
                l.off_left--;
                snprintf(l.launch, sizeof(l.launch), "%s", launch);
                if (!learned_save(r->name, &l, NULL)) VKB_WARN("performance plus: steam%s: an off start could not be saved", r->name);
                r->state = "off (a recorded problem: tried again after its starts off)";
                VKB_INFO("performance plus: steam%s off in this start (%s; tried again after %d more start%s)", r->name, l.why, l.off_left,
                         l.off_left == 1 ? "" : "s");
            } else if (!l.on && fresh) { /* its starts off are over: tried again */
                l.on = 1;
                turning = 1;
                why = "tried again";
            } else if (!l.on) r->state = "off (a recorded problem: tried again after its starts off)";
            if (l.on && turning) {
                uint64_t ram = vkb_memtotal_mb();
                l.used = 0;
                l.ready = t->dxvk || !ram || ram >= ROOM_RAM_MB;
            }
            if (l.on && !l.used && !l.ready && have && !here) l.ready = 1; /* a new driver build: vkd3d-proton's cache goes anyway */
            if (l.on && !l.used && !l.ready) { /* vkd3d-proton under ROOM_RAM_MB: on once a session had memory to spare */
                r->state = "on by default, waiting for memory";
                r->wait = 1;
                if (fresh) {
                    snprintf(l.launch, sizeof(l.launch), "%s", launch);
                    snprintf(l.driver, sizeof(l.driver), "%s", driver); /* a file without it is read as none */
                    l.pending = 0;
                    if (turning) snprintf(l.why, sizeof(l.why), "%s", why ? why : "on by default");
                    if (!learned_save(r->name, &l, NULL)) VKB_WARN("performance plus: steam%s: a waiting start could not be saved", r->name);
                    VKB_INFO("performance plus: steam%s waiting for memory (%s, %llu MB of RAM: on from the start after a session with %u MB "
                             "to spare; its shaders are built again once)", r->name, l.why, (unsigned long long)vkb_memtotal_mb(), ROOM_MB);
                }
            } else if (l.on) {
                if (probe < 0 || (probe == 0 && !(here && l.used))) r->state = "on by default, the probe has not passed here";
                else {
                    st = 1;
                    s->remembered = probe == 0;
                    r->state = "on now (default)";
                    if (fresh || !l.used || !here)
                        VKB_INFO("performance plus: steam%s on in this start (%s; on %s; VKBRIDGE_SSBO_ALIGN=0: off)", r->name,
                                 why ? why : "kept", driver);
                    snprintf(l.driver, sizeof(l.driver), "%s", driver);
                    /* pending from its first presentable image until frames show (lead 5797: GTA's Launcher.exe, a DXVK device that
                     * never presents, opened the start, and a quit at the launcher turned it off for two starts) */
                    l.used = 1;
                    l.pending = 0;
                    l.off_left = 0;
                    snprintf(l.launch, sizeof(l.launch), "%s", launch);
                    if (why) snprintf(l.why, sizeof(l.why), "%s", why);
                    if (!learned_save(r->name, &l, NULL)) VKB_WARN("performance plus: steam%s: a start with it could not be saved", r->name);
                    pthread_mutex_lock(&offer_lk);
                    r->learned_on = 1;
                    pthread_mutex_unlock(&offer_lk);
                }
            }
        }
        pthread_mutex_unlock(&learned_lk);
        __atomic_store_n(&s->lstate, st, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&t->lock);
    return st == 1;
}

int vkb_ssbo_learn_on; /* a game state is kept (on by default): server_lostlog.c hands the fault lines here too */

/* pid made a presentable (dma-buf) image (server_emu_layer.c, server_dmabuf_ahb.c): what a swapchain does. A learned start with it on is
 * pending from here until FRAMES_SHOWN frames (a helper that never presents opens no recorded problem). */
void vkb_ssbo_presentable(int pid)
{
    if (pid <= 0 || !__atomic_load_n(&vkb_ssbo_learn_on, __ATOMIC_RELAXED)) return;
    vkb_ssbo_offer *r = NULL;
    pthread_mutex_lock(&offer_lk);
    for (int i = 0; i < OFFER_PROCS && !r; i++)
        if (offers[i].pid == pid && offers[i].learned_on) r = &offers[i];
    pthread_mutex_unlock(&offer_lk);
    if (!r || __atomic_load_n(&r->undone, __ATOMIC_ACQUIRE) || __atomic_load_n(&r->framed, __ATOMIC_ACQUIRE) ||
        __atomic_exchange_n(&r->armed, 1, __ATOMIC_ACQ_REL))
        return;
    pp_job_start(r->name, PP_ARM, "a presentable image");
}

/* Frames of pid in the last second (server_perf.c): a learned start that has shown FRAMES_SHOWN is no longer pending */
void vkb_ssbo_shown(int pid, uint64_t frames)
{
    if (pid <= 0 || !frames || !__atomic_load_n(&vkb_ssbo_learn_on, __ATOMIC_RELAXED)) return;
    vkb_ssbo_offer *r = NULL;
    pthread_mutex_lock(&offer_lk);
    for (int i = 0; i < OFFER_PROCS && !r; i++)
        if (offers[i].pid == pid && offers[i].learned_on) r = &offers[i];
    int enough = r && (r->shown += frames) >= FRAMES_SHOWN;
    pthread_mutex_unlock(&offer_lk);
    if (enough && !__atomic_load_n(&r->undone, __ATOMIC_ACQUIRE) && !__atomic_exchange_n(&r->framed, 1, __ATOMIC_ACQ_REL))
        pp_job_start(r->name, PP_FRAMES, "frames shown");
}

/* A perf window of pid with frames (server_perf.c): a start with it on is no longer pending; a game that waits for memory: how much there is */
void vkb_ssbo_frames(int pid)
{
    if (pid <= 0) return;
    vkb_ssbo_offer *r = NULL;
    pthread_mutex_lock(&offer_lk);
    for (int i = 0; i < OFFER_PROCS && !r; i++)
        if (offers[i].pid == pid && (offers[i].learned_on || offers[i].wait)) r = &offers[i];
    pthread_mutex_unlock(&offer_lk);
    if (!r || __atomic_load_n(&r->undone, __ATOMIC_ACQUIRE)) return;
    if (r->learned_on) {
        if (!__atomic_exchange_n(&r->framed, 1, __ATOMIC_ACQ_REL)) pp_job_start(r->name, PP_FRAMES, "frames shown");
        return;
    }
    uint64_t mb = vkb_memavail_kb() >> 10;
    if (!mb || r->tight) return; /* unknown, or tight once: this session says nothing more */
    if (mb < ROOM_MB) {
        r->tight = 1;
        pp_job_start(r->name, PP_TIGHT, "waits (too little memory to spare in its last session)");
    } else if (++r->room == ROOM_WINDOWS) pp_job_start(r->name, PP_READY, "on from its next start (memory to spare for a whole session)");
}

/* A GPU fault line of these processes, or a device lost (server_lostlog.c): with it on, it comes off for OFF_STARTS starts; in a start
 * without it nothing changes (the fault is the game's own) */
void vkb_ssbo_fault(const int *pids, int n, const char *what)
{
    for (int k = 0; k < n; k++) {
        vkb_ssbo_offer *r = NULL;
        pthread_mutex_lock(&offer_lk);
        for (int i = 0; i < OFFER_PROCS && !r; i++)
            if (offers[i].pid == pids[k] && offers[i].learn) r = &offers[i];
        pthread_mutex_unlock(&offer_lk);
        if (!r) continue;
        __atomic_store_n(&r->faulted, 1, __ATOMIC_RELEASE);
        if (!r->learned_on || __atomic_exchange_n(&r->undone, 1, __ATOMIC_ACQ_REL)) continue;
        char why[96];
        snprintf(why, sizeof(why), "%s with it on", what);
        pp_job_start(r->name, PP_FAULT, why);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL of_CreateBufferView(VkDevice device, const VkBufferViewCreateInfo *ci, const VkAllocationCallbacks *a,
                                                          VkBufferView *out)
{
    vkb_ssbo_offer_dev *d = offer_dev_of(device);
    if (!d) return VK_ERROR_INITIALIZATION_FAILED; /* not reached: every device whose table holds this has a slot (or its table) */
    VkResult res = d->create(device, ci, a, out);
    if (res != VK_SUCCESS) return res;
    __atomic_add_fetch(&d->r->all_views, 1, __ATOMIC_RELAXED);
    if (ci->format == VK_FORMAT_R32_UINT && __atomic_add_fetch(&d->r->views, 1, __ATOMIC_ACQ_REL) == OFFER_VIEWS) offer_try(d->r);
    return res;
}

static void offer_device_init(vkb_srv_table *t)
{
    vkb_ssbo_offer *r = t->parent ? t->parent->ssbo_offer : NULL;
    if (!r || !t->dt.vkCreateBufferView) return;
    vkb_ssbo_offer_dev *d = calloc(1, sizeof(*d));
    if (!d) return;
    d->r = r;
    d->create = t->dt.vkCreateBufferView;
    d->device = t->device;
    int slot = -1;
    for (int i = 0; i < OFFER_DEVS && slot < 0; i++) {
        vkb_ssbo_offer_dev *none = NULL;
        if (__atomic_compare_exchange_n(&offer_devs[i], &none, d, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) slot = i;
    }
    if (slot < 0) { /* 64 devices with the offer alive at once: this one is not counted */
        free(d);
        return;
    }
    t->dt.vkCreateBufferView = of_CreateBufferView;
    t->ssbo_offer_dev = d;
    /* host seam: n GPU-bound windows as server_perf.c would hand them (the lavapipe check presents nothing) */
    const char *w = getenv("VKBRIDGE_TEST_PERFPLUS_WINDOWS"), *fr = getenv("VKBRIDGE_TEST_PERFPLUS_FRAMES");
    for (int i = w ? atoi(w) : 0; i > 0; i--) vkb_ssbo_window(r->pid, "GPU", 95);
    for (int i = fr ? atoi(fr) : 0; i > 0; i--) vkb_ssbo_frames(r->pid);
    const char *pr = getenv("VKBRIDGE_TEST_PERFPLUS_PRESENTABLE"); /* host seam: a swapchain's dma-buf images (none on lavapipe here) */
    if (pr && *pr == '1') vkb_ssbo_presentable(r->pid);
    const char *sh = getenv("VKBRIDGE_TEST_PERFPLUS_SHOWN"); /* so many frames */
    if (sh) vkb_ssbo_shown(r->pid, (uint64_t)atoi(sh));
}

static void offer_device_destroy(vkb_srv_table *t)
{
    vkb_ssbo_offer_dev *d = t->ssbo_offer_dev;
    if (!d) return;
    offer_reach(d->r, "at a device's end");
    if (t->dt.vkCreateBufferView == of_CreateBufferView) t->dt.vkCreateBufferView = d->create;
    t->ssbo_offer_dev = NULL;
    for (int i = 0; i < OFFER_DEVS; i++) {
        vkb_ssbo_offer_dev *mine = d;
        __atomic_compare_exchange_n(&offer_devs[i], &mine, NULL, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    free(d); /* the device is being destroyed: no create of its views runs now (Vulkan's rules) */
}

/* Over every other layer's property queries (last at vkCreateInstance) */
void vkb_ssbo_instance_install(vkb_srv_table *t)
{
    int src = 0;
    const char *v = vkb_srv_env_src("VKBRIDGE_SSBO_ALIGN", &src);
    int unset = !v || !*v;
    /* an unmarked vkd3d-proton whose game's row says its root signatures fit the 7 sets */
    const char *fv = vkb_srv_env("VKBRIDGE_SSBO_VKD3D_FITS");
    int fits = t->vkd3d && !t->vkd3d_share && fv && !strcmp(fv, "1");
    /* the default's engines: DXVK and a vkd3d-proton with the share mark or a FITS row (a stock one hangs at start: 8 sets, DRG) */
    const char *dwho = !VKB_SSBO_DEFAULT_ON ? NULL : t->dxvk ? "DXVK" : t->vkd3d_share ? "vkd3d-proton with the shared storage-buffer set"
                     : fits ? "vkd3d-proton whose root signatures fit (VKBRIDGE_SSBO_VKD3D_FITS=1)" : NULL;
    /* The counts are logged in every game process of these engines, for calibration (which games use the path it changes) */
    {
        int safe = t->dxvk || t->vkd3d_share || fits;
        if (unset) offer_attach(t, dwho ? "on by default" : "off (a stock vkd3d-proton)");
        else offer_attach(t, (is_auto(v) && safe) || parse_align(v) ? "on now" : "off by choice");
    }
    if (is_auto(v)) {
        /* auto (the player's On, a built-in row): only the engines known to take the lower value */
        const char *who = t->dxvk ? "DXVK" : t->vkd3d_share ? "vkd3d-proton with the shared storage-buffer set"
                        : fits ? "vkd3d-proton whose root signatures fit (VKBRIDGE_SSBO_VKD3D_FITS=1)" : NULL;
        if (!who) return;
        vkb_ssbo_inst *s = inst_new(t);
        if (!s) return;
        s->asked = 16, s->dflt = 1;
        snprintf(s->src, sizeof(s->src), "auto for %s from %s", who, vkb_env_src_name(src));
        if (t->dt.vkGetPhysicalDeviceProperties) s->p1 = t->dt.vkGetPhysicalDeviceProperties, t->dt.vkGetPhysicalDeviceProperties = ssbo_GetPhysicalDeviceProperties;
        if (t->dt.vkGetPhysicalDeviceProperties2)
            s->p2 = t->dt.vkGetPhysicalDeviceProperties2, t->dt.vkGetPhysicalDeviceProperties2 = ssbo_GetPhysicalDeviceProperties2;
        return;
    }
    if (unset) {
        /* not decided anywhere: on from the first start; with the game's state kept (a Steam app id), off for OFF_STARTS starts after
         * a recorded problem (learned_check at the first query) */
        if (!dwho) return;
        vkb_ssbo_offer *r = t->ssbo_offer;
        vkb_ssbo_inst *s = inst_new(t);
        if (!s) return;
        s->asked = 16, s->dflt = 1;
        if (r && keep_state()) {
            r->learn = 1;
            s->learned = 1;
            __atomic_store_n(&vkb_ssbo_learn_on, 1, __ATOMIC_RELAXED);
        }
        snprintf(s->src, sizeof(s->src), "default for %s", dwho);
        if (t->dt.vkGetPhysicalDeviceProperties) s->p1 = t->dt.vkGetPhysicalDeviceProperties, t->dt.vkGetPhysicalDeviceProperties = ssbo_GetPhysicalDeviceProperties;
        if (t->dt.vkGetPhysicalDeviceProperties2)
            s->p2 = t->dt.vkGetPhysicalDeviceProperties2, t->dt.vkGetPhysicalDeviceProperties2 = ssbo_GetPhysicalDeviceProperties2;
        return;
    }
    uint32_t a = parse_align(v);
    if (!a) {
        if (v && *v && strcmp(v, "0")) VKB_WARN("ssbo align: VKBRIDGE_SSBO_ALIGN=%s is not auto or one of 4, 8, 16, 32 ... 256; off", v);
        return;
    }
    vkb_ssbo_inst *s = inst_new(t);
    if (!s) return;
    s->asked = a;
    snprintf(s->src, sizeof(s->src), "%s", vkb_env_src_name(src));
    if (t->dt.vkGetPhysicalDeviceProperties) s->p1 = t->dt.vkGetPhysicalDeviceProperties, t->dt.vkGetPhysicalDeviceProperties = ssbo_GetPhysicalDeviceProperties;
    if (t->dt.vkGetPhysicalDeviceProperties2)
        s->p2 = t->dt.vkGetPhysicalDeviceProperties2, t->dt.vkGetPhysicalDeviceProperties2 = ssbo_GetPhysicalDeviceProperties2;
}

void vkb_ssbo_instance_destroy(vkb_srv_table *t)
{
    t->ssbo_offer = NULL; /* the record stays (its process may make another instance) */
    free(t->ssbo_inst);
    t->ssbo_inst = NULL;
}

/* ------------------------------------------------------------------ the device: binds counted */

/* A bounded lock-free table of handle -> record. A record is made at the handle's creation and freed at its destruction
 * (never while in use: Vulkan's rules); readers compare keys and read the value only for their own key. */
#define SMAP_SLOTS 8192u
#define SMAP_PROBE 64u
#define SMAP_TOMB (~(uint64_t)0)

typedef struct sslot {
    uint64_t key;
    void *val;
} sslot;

static unsigned smap_h(uint64_t k) { return (unsigned)((k * 0x9e3779b97f4a7c15ull) >> 40) & (SMAP_SLOTS - 1); }

static int smap_put(sslot *m, uint64_t key, void *val)
{
    if (!key || key == SMAP_TOMB) return 0;
    unsigned h = smap_h(key);
    for (unsigned i = 0; i < SMAP_PROBE; i++) {
        sslot *s = &m[(h + i) & (SMAP_SLOTS - 1)];
        uint64_t k = __atomic_load_n(&s->key, __ATOMIC_ACQUIRE);
        if ((k == 0 || k == SMAP_TOMB) && __atomic_compare_exchange_n(&s->key, &k, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s->val, val, __ATOMIC_RELEASE);
            return 1;
        }
    }
    return 0;
}

static void *smap_get(sslot *m, uint64_t key)
{
    unsigned h = smap_h(key);
    for (unsigned i = 0; i < SMAP_PROBE; i++) {
        sslot *s = &m[(h + i) & (SMAP_SLOTS - 1)];
        uint64_t k = __atomic_load_n(&s->key, __ATOMIC_ACQUIRE);
        if (k == key) return __atomic_load_n(&s->val, __ATOMIC_ACQUIRE);
        if (!k) return NULL;
    }
    return NULL;
}

static void *smap_del(sslot *m, uint64_t key)
{
    unsigned h = smap_h(key);
    for (unsigned i = 0; i < SMAP_PROBE; i++) {
        sslot *s = &m[(h + i) & (SMAP_SLOTS - 1)];
        uint64_t k = __atomic_load_n(&s->key, __ATOMIC_ACQUIRE);
        if (k == key) {
            void *v = __atomic_exchange_n(&s->val, NULL, __ATOMIC_ACQ_REL);
            __atomic_store_n(&s->key, SMAP_TOMB, __ATOMIC_RELEASE);
            return v;
        }
        if (!k) return NULL;
    }
    return NULL;
}

static void smap_free_all(sslot *m)
{
    for (unsigned i = 0; i < SMAP_SLOTS; i++) free(m[i].val), m[i].val = NULL, m[i].key = 0;
}

/* A template's storage-buffer entries (offsets into its data as the server gets it: the client packs it) */
typedef struct tmpl_rec {
    uint32_t n;
    struct {
        uint32_t offset, stride, count;
    } e[];
} tmpl_rec;

/* A set layout's dynamic descriptors in binding order (1: storage, 0: uniform); only layouts with dynamic descriptors */
typedef struct dyn_rec {
    uint32_t n, any_storage;
    uint8_t storage[];
} dyn_rec;

/* A pipeline layout's sets' dynamic descriptors; only layouts with a dynamic storage buffer */
typedef struct pl_rec {
    uint32_t nsets;
    uint32_t first[33]; /* set i's dynamic descriptors are flags[first[i] .. first[i + 1]) */
    uint8_t flags[];
} pl_rec;

enum { K_SET, K_TMPL, K_PUSH, K_DYN, K_COUNT };
static const char *const k_name[K_COUNT] = {"sets", "templates", "pushes", "dynamic"};

typedef struct vkb_ssbo_dev {
    vkb_srv_table *t;
    uint32_t drv, ours;
    PFN_vkUpdateDescriptorSets update;
    PFN_vkUpdateDescriptorSetWithTemplate update_template;
    PFN_vkCreateDescriptorUpdateTemplate create_template;
    PFN_vkDestroyDescriptorUpdateTemplate destroy_template;
    PFN_vkCmdPushDescriptorSet push;
    PFN_vkCmdPushDescriptorSet2 push2;
    PFN_vkCmdPushDescriptorSetWithTemplate push_template;
    PFN_vkCreateDescriptorSetLayout create_dsl;
    PFN_vkDestroyDescriptorSetLayout destroy_dsl;
    PFN_vkCreatePipelineLayout create_pl;
    PFN_vkDestroyPipelineLayout destroy_pl;
    PFN_vkCmdBindDescriptorSets bind;
    PFN_vkCmdBindDescriptorSets2 bind2;
    sslot templates[SMAP_SLOTS], dsls[SMAP_SLOTS], pls[SMAP_SLOTS];
    uint64_t n[K_COUNT], below; /* atomic: binds at offsets the driver does not allow; of all of them, those not aligned to ours */
    uint64_t shown[K_COUNT], shown_below; /* the last line's (its writer only) */
    uint64_t last_ns;           /* atomic: the last line's time (0: none yet) */
    int first_told;             /* atomic */
} vkb_ssbo_dev;

static vkb_ssbo_dev *dev_of(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    return t ? t->ssbo_dev : NULL;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void totals(vkb_ssbo_dev *d, const char *when, uint64_t *base, uint64_t base_below)
{
    uint64_t n[K_COUNT], all = 0, below = __atomic_load_n(&d->below, __ATOMIC_RELAXED) - base_below;
    for (int k = 0; k < K_COUNT; k++) n[k] = __atomic_load_n(&d->n[k], __ATOMIC_RELAXED) - (base ? base[k] : 0), all += n[k];
    VKB_INFO("ssbo align: device %u: storage buffers bound at offsets the driver's %u does not allow, %s: %llu (%s %llu, %s %llu, %s %llu, "
             "%s %llu); not aligned to %u either: %llu",
             d->t->id, d->drv, when, (unsigned long long)all, k_name[0], (unsigned long long)n[0], k_name[1], (unsigned long long)n[1],
             k_name[2], (unsigned long long)n[2], k_name[3], (unsigned long long)n[3], d->ours, (unsigned long long)below);
}

/* A bind at offset off of kind k; cheap unless off is one the driver does not allow */
static inline void note(vkb_ssbo_dev *d, int k, VkDeviceSize off)
{
    if (!(off & (d->drv - 1))) return;
    __atomic_fetch_add(&d->n[k], 1, __ATOMIC_RELAXED);
    if (off & (d->ours - 1)) __atomic_fetch_add(&d->below, 1, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&d->first_told, 1, __ATOMIC_RELAXED))
        VKB_INFO("ssbo align: device %u: the first storage buffer bound at an offset the driver's %u does not allow: %llu (%s)", d->t->id,
                 d->drv, (unsigned long long)off, k_name[k]);
    uint64_t now = now_ns(), last = __atomic_load_n(&d->last_ns, __ATOMIC_RELAXED);
    if (!last) {
        __atomic_compare_exchange_n(&d->last_ns, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return;
    }
    if (now - last < 10000000000ull || !__atomic_compare_exchange_n(&d->last_ns, &last, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    /* this thread won the window: its line, and the counts it showed */
    uint64_t snap[K_COUNT];
    for (int i = 0; i < K_COUNT; i++) snap[i] = __atomic_load_n(&d->n[i], __ATOMIC_RELAXED);
    uint64_t snap_below = __atomic_load_n(&d->below, __ATOMIC_RELAXED);
    char when[48];
    snprintf(when, sizeof(when), "in the last %.0f s", (double)(now - last) / 1e9);
    totals(d, when, d->shown, d->shown_below);
    memcpy(d->shown, snap, sizeof(snap));
    d->shown_below = snap_below;
}

static int is_ssbo(VkDescriptorType ty) { return ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC; }

static void note_writes(vkb_ssbo_dev *d, int k, uint32_t nw, const VkWriteDescriptorSet *w)
{
    for (uint32_t i = 0; i < nw; i++)
        if (is_ssbo(w[i].descriptorType) && w[i].pBufferInfo)
            for (uint32_t j = 0; j < w[i].descriptorCount; j++) note(d, k, w[i].pBufferInfo[j].offset);
}

static void note_template(vkb_ssbo_dev *d, int k, VkDescriptorUpdateTemplate tmpl, const void *data)
{
    const tmpl_rec *r = data ? smap_get(d->templates, (uint64_t)tmpl) : NULL;
    for (uint32_t i = 0; r && i < r->n; i++)
        for (uint32_t j = 0; j < r->e[i].count; j++)
            note(d, k, ((const VkDescriptorBufferInfo *)((const uint8_t *)data + r->e[i].offset + (size_t)j * r->e[i].stride))->offset);
}

static void note_dynamic(vkb_ssbo_dev *d, VkPipelineLayout layout, uint32_t first, uint32_t count, uint32_t ndyn, const uint32_t *dyn)
{
    const pl_rec *r = ndyn && dyn ? smap_get(d->pls, (uint64_t)layout) : NULL;
    if (!r) return;
    uint32_t idx = 0;
    for (uint32_t s = first; s < first + count && s < r->nsets && idx < ndyn; s++)
        for (uint32_t j = r->first[s]; j < r->first[s + 1] && idx < ndyn; j++, idx++)
            if (r->flags[j]) note(d, K_DYN, dyn[idx]);
}

static VKAPI_ATTR void VKAPI_CALL sb_UpdateDescriptorSets(VkDevice device, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                          const VkCopyDescriptorSet *cp)
{
    vkb_ssbo_dev *d = dev_of();
    note_writes(d, K_SET, nw, w);
    d->update(device, nw, w, nc, cp);
}

static VKAPI_ATTR void VKAPI_CALL sb_UpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate tmpl,
                                                                     const void *data)
{
    vkb_ssbo_dev *d = dev_of();
    note_template(d, K_TMPL, tmpl, data);
    d->update_template(device, set, tmpl, data);
}

static VKAPI_ATTR VkResult VKAPI_CALL sb_CreateDescriptorUpdateTemplate(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                        const VkAllocationCallbacks *a, VkDescriptorUpdateTemplate *out)
{
    vkb_ssbo_dev *d = dev_of();
    VkResult r = d->create_template(device, ci, a, out);
    if (r != VK_SUCCESS) return r;
    uint32_t n = 0;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; i++) n += is_ssbo(ci->pDescriptorUpdateEntries[i].descriptorType);
    if (!n) return r;
    tmpl_rec *t = malloc(sizeof(*t) + n * sizeof(t->e[0]));
    if (!t) return r;
    t->n = 0;
    for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &ci->pDescriptorUpdateEntries[i];
        if (!is_ssbo(e->descriptorType)) continue;
        t->e[t->n].offset = (uint32_t)e->offset, t->e[t->n].stride = (uint32_t)e->stride, t->e[t->n].count = e->descriptorCount;
        t->n++;
    }
    if (!smap_put(d->templates, (uint64_t)*out, t)) free(t);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL sb_DestroyDescriptorUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate tmpl, const VkAllocationCallbacks *a)
{
    vkb_ssbo_dev *d = dev_of();
    if (tmpl) free(smap_del(d->templates, (uint64_t)tmpl));
    d->destroy_template(device, tmpl, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL sb_CreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *ci,
                                                                   const VkAllocationCallbacks *a, VkDescriptorSetLayout *out)
{
    vkb_ssbo_dev *d = dev_of();
    VkResult r = d->create_dsl(device, ci, a, out);
    if (r != VK_SUCCESS) return r;
    uint32_t n = 0, storage = 0;
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        VkDescriptorType ty = ci->pBindings[i].descriptorType;
        if (ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) n += ci->pBindings[i].descriptorCount;
        storage |= ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC && ci->pBindings[i].descriptorCount;
    }
    if (!n || n > 4096) return r;
    dyn_rec *rec = malloc(sizeof(*rec) + n);
    if (!rec) return r;
    /* dynamic offsets go in binding-number order */
    rec->n = 0;
    rec->any_storage = storage;
    uint32_t prev = 0;
    int any = 0;
    for (;;) {
        const VkDescriptorSetLayoutBinding *next = NULL;
        for (uint32_t i = 0; i < ci->bindingCount; i++) {
            const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];
            if ((any && b->binding <= prev) || (next && b->binding >= next->binding)) continue;
            next = b;
        }
        if (!next) break;
        prev = next->binding, any = 1;
        if (next->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || next->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)
            for (uint32_t j = 0; j < next->descriptorCount; j++) rec->storage[rec->n++] = next->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    }
    if (!smap_put(d->dsls, (uint64_t)*out, rec)) free(rec);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL sb_DestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout l, const VkAllocationCallbacks *a)
{
    vkb_ssbo_dev *d = dev_of();
    if (l) free(smap_del(d->dsls, (uint64_t)l));
    d->destroy_dsl(device, l, a);
}

static VKAPI_ATTR VkResult VKAPI_CALL sb_CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *ci, const VkAllocationCallbacks *a,
                                                              VkPipelineLayout *out)
{
    vkb_ssbo_dev *d = dev_of();
    VkResult r = d->create_pl(device, ci, a, out);
    if (r != VK_SUCCESS || ci->setLayoutCount > 32) return r;
    /* only a layout with a set layout holding a dynamic storage buffer gets a record */
    uint32_t total = 0;
    int any = 0;
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) {
        const dyn_rec *s = ci->pSetLayouts[i] ? smap_get(d->dsls, (uint64_t)ci->pSetLayouts[i]) : NULL;
        if (s) total += s->n, any |= s->any_storage != 0;
    }
    if (!any) return r;
    pl_rec *p = malloc(sizeof(*p) + total);
    if (!p) return r;
    p->nsets = ci->setLayoutCount;
    uint32_t at = 0;
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) {
        p->first[i] = at;
        const dyn_rec *s = ci->pSetLayouts[i] ? smap_get(d->dsls, (uint64_t)ci->pSetLayouts[i]) : NULL;
        if (s) memcpy(p->flags + at, s->storage, s->n), at += s->n;
    }
    p->first[ci->setLayoutCount] = at;
    if (!smap_put(d->pls, (uint64_t)*out, p)) free(p);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL sb_DestroyPipelineLayout(VkDevice device, VkPipelineLayout l, const VkAllocationCallbacks *a)
{
    vkb_ssbo_dev *d = dev_of();
    if (l) free(smap_del(d->pls, (uint64_t)l));
    d->destroy_pl(device, l, a);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set,
                                                          uint32_t nw, const VkWriteDescriptorSet *w)
{
    vkb_ssbo_dev *d = dev_of();
    note_writes(d, K_PUSH, nw, w);
    d->push(cb, bp, layout, set, nw, w);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdPushDescriptorSet2(VkCommandBuffer cb, const VkPushDescriptorSetInfo *info)
{
    vkb_ssbo_dev *d = dev_of();
    note_writes(d, K_PUSH, info->descriptorWriteCount, info->pDescriptorWrites);
    d->push2(cb, info);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate tmpl, VkPipelineLayout layout,
                                                                      uint32_t set, const void *data)
{
    vkb_ssbo_dev *d = dev_of();
    note_template(d, K_PUSH, tmpl, data);
    d->push_template(cb, tmpl, layout, set, data);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first,
                                                           uint32_t count, const VkDescriptorSet *sets, uint32_t ndyn, const uint32_t *dyn)
{
    vkb_ssbo_dev *d = dev_of();
    if (ndyn) note_dynamic(d, layout, first, count, ndyn, dyn);
    d->bind(cb, bp, layout, first, count, sets, ndyn, dyn);
}

static VKAPI_ATTR void VKAPI_CALL sb_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *info)
{
    vkb_ssbo_dev *d = dev_of();
    if (info->dynamicOffsetCount) note_dynamic(d, info->layout, info->firstSet, info->descriptorSetCount, info->dynamicOffsetCount, info->pDynamicOffsets);
    d->bind2(cb, info);
}

/* Over the layers that see descriptors (after server_bvmap.c): only where this device's instance reported a lower value
 * for this physical device */
void vkb_ssbo_device_init(vkb_srv_table *t)
{
    offer_device_init(t); /* the Performance Plus offer: only where it is not in force, so never with the counts below */
    vkb_ssbo_inst *s = t->parent ? t->parent->ssbo_inst : NULL;
    uint32_t ours = s ? __atomic_load_n(&s->ours, __ATOMIC_ACQUIRE) : 0;
    if (!ours || s->pd != t->physical || s->drv <= ours) return;
    vkb_dispatch *dt = &t->dt;
    if (!dt->vkUpdateDescriptorSets || !dt->vkCreateDescriptorSetLayout || !dt->vkCreatePipelineLayout || !dt->vkCmdBindDescriptorSets) return;
    vkb_ssbo_dev *d = calloc(1, sizeof(*d));
    if (!d) return;
    d->t = t;
    d->drv = s->drv;
    d->ours = ours;
    d->update = dt->vkUpdateDescriptorSets;
    dt->vkUpdateDescriptorSets = sb_UpdateDescriptorSets;
    if (dt->vkUpdateDescriptorSetWithTemplate && dt->vkCreateDescriptorUpdateTemplate && dt->vkDestroyDescriptorUpdateTemplate) {
        d->update_template = dt->vkUpdateDescriptorSetWithTemplate;
        d->create_template = dt->vkCreateDescriptorUpdateTemplate;
        d->destroy_template = dt->vkDestroyDescriptorUpdateTemplate;
        d->push_template = dt->vkCmdPushDescriptorSetWithTemplate;
        dt->vkUpdateDescriptorSetWithTemplate = sb_UpdateDescriptorSetWithTemplate;
        dt->vkCreateDescriptorUpdateTemplate = sb_CreateDescriptorUpdateTemplate;
        dt->vkDestroyDescriptorUpdateTemplate = sb_DestroyDescriptorUpdateTemplate;
        if (d->push_template) dt->vkCmdPushDescriptorSetWithTemplate = sb_CmdPushDescriptorSetWithTemplate;
    }
    d->push = dt->vkCmdPushDescriptorSet;
    d->push2 = dt->vkCmdPushDescriptorSet2;
    if (d->push) dt->vkCmdPushDescriptorSet = sb_CmdPushDescriptorSet;
    if (d->push2) dt->vkCmdPushDescriptorSet2 = sb_CmdPushDescriptorSet2;
    if (dt->vkDestroyDescriptorSetLayout && dt->vkDestroyPipelineLayout) {
        d->create_dsl = dt->vkCreateDescriptorSetLayout;
        d->destroy_dsl = dt->vkDestroyDescriptorSetLayout;
        d->create_pl = dt->vkCreatePipelineLayout;
        d->destroy_pl = dt->vkDestroyPipelineLayout;
        d->bind = dt->vkCmdBindDescriptorSets;
        d->bind2 = dt->vkCmdBindDescriptorSets2;
        dt->vkCreateDescriptorSetLayout = sb_CreateDescriptorSetLayout;
        dt->vkDestroyDescriptorSetLayout = sb_DestroyDescriptorSetLayout;
        dt->vkCreatePipelineLayout = sb_CreatePipelineLayout;
        dt->vkDestroyPipelineLayout = sb_DestroyPipelineLayout;
        dt->vkCmdBindDescriptorSets = sb_CmdBindDescriptorSets;
        if (d->bind2) dt->vkCmdBindDescriptorSets2 = sb_CmdBindDescriptorSets2;
    }
    t->ssbo_dev = d;
    VKB_INFO("ssbo align: device %u: minStorageBufferOffsetAlignment %u in force (the driver's %u): storage buffers bound at offsets the "
             "driver does not allow are counted",
             t->id, ours, d->drv);
}

void vkb_ssbo_device_destroy(vkb_srv_table *t)
{
    offer_device_destroy(t);
    vkb_ssbo_dev *d = t->ssbo_dev;
    if (!d) return;
    totals(d, "over its life", NULL, 0);
    vkb_dispatch *dt = &t->dt;
#define SB_UNHOOK(field, mine, saved)                                                                                                      \
    do {                                                                                                                                   \
        if (dt->field == mine) dt->field = d->saved;                                                                                       \
    } while (0)
    SB_UNHOOK(vkUpdateDescriptorSets, sb_UpdateDescriptorSets, update);
    SB_UNHOOK(vkUpdateDescriptorSetWithTemplate, sb_UpdateDescriptorSetWithTemplate, update_template);
    SB_UNHOOK(vkCreateDescriptorUpdateTemplate, sb_CreateDescriptorUpdateTemplate, create_template);
    SB_UNHOOK(vkDestroyDescriptorUpdateTemplate, sb_DestroyDescriptorUpdateTemplate, destroy_template);
    SB_UNHOOK(vkCmdPushDescriptorSetWithTemplate, sb_CmdPushDescriptorSetWithTemplate, push_template);
    SB_UNHOOK(vkCmdPushDescriptorSet, sb_CmdPushDescriptorSet, push);
    SB_UNHOOK(vkCmdPushDescriptorSet2, sb_CmdPushDescriptorSet2, push2);
    SB_UNHOOK(vkCreateDescriptorSetLayout, sb_CreateDescriptorSetLayout, create_dsl);
    SB_UNHOOK(vkDestroyDescriptorSetLayout, sb_DestroyDescriptorSetLayout, destroy_dsl);
    SB_UNHOOK(vkCreatePipelineLayout, sb_CreatePipelineLayout, create_pl);
    SB_UNHOOK(vkDestroyPipelineLayout, sb_DestroyPipelineLayout, destroy_pl);
    SB_UNHOOK(vkCmdBindDescriptorSets, sb_CmdBindDescriptorSets, bind);
    SB_UNHOOK(vkCmdBindDescriptorSets2, sb_CmdBindDescriptorSets2, bind2);
#undef SB_UNHOOK
    smap_free_all(d->templates);
    smap_free_all(d->dsls);
    smap_free_all(d->pls);
    t->ssbo_dev = NULL;
    free(d);
}
