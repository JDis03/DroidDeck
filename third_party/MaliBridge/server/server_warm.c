/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim
 *
 * W2 S2 part 2: the warm replay with no game. After a bridge update that changes what our rewrites hand the driver, a game's
 * first session compiles again every pipeline whose driver input changed, in play. Its recipe (server_recipe_layer.c, recorded
 * for every game) holds what the game created and '<recipe>.dev' how it made its instance and device; this file makes them
 * again with no game running and replays the recipe, so that the game's next start finds them.
 *
 * How: '<cache dir>/warm' (one game key a line, e.g. "steam1245620"; the app writes it when the phone is idle) is looked at
 * every second by a thread of its own. For each key the newest '<key>-*.vkrcp.dev' of a device that made pipelines is read and this server connects to its
 * OWN socket as a client would: a hello under "mbwarm@<key>.warm#x<dxvk>.<vkd3d>" (the game's translator ids), vkCreateInstance
 * with the game's instance create info, vkCreateDevice with the game's device create info, both exactly as its client sent
 * them. Everything a game's device gets runs (its preset by app id, every layer and rewrite); the pipeline cache layer takes
 * the key "<game>.warm" as a pre-caching kind ('<game>.warm.<n>.vkpc', taken in at the game's next start, the game's own
 * file's keys read so only what it lacks is made) and the recipe layer reads the game's recipe and replays it (VKBRIDGE_WARM_THREADS, 4,
 * nice 10, 1 under 1.5 GB MemAvailable; the background gate, the memory-low stop, crash containment and the .bad list, as at a game's start). Any other
 * program's hello stops it between two creates (<= one compile in flight); the device then goes, which saves the warm file.
 * No wire change: the requests are the ones every client sends. VKBRIDGE_WARM=0 (server environment or <cache dir>/env):
 * no thread.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define WARM_MAGIC "VKBRDEV2"
#define WARM_MAGIC1 "VKBRDEV1"
#define WARM_POLL_S 1
#define WARM_KEYS_MAX 16

static double now_s(void);
static char w_sock[256];
static int w_running; /* a warm replay is on (atomic) */
static int w_stop;    /* another program said hello: stop (atomic) */
static int w_handing; /* the game of the warm replay opens its cache: stop and hand the warm file over (atomic) */
static int w_saved;   /* the warm device of the current key is gone (its warm file saved), or there is none (atomic) */
static pthread_mutex_t w_lock = PTHREAD_MUTEX_INITIALIZER;
static char w_key[48];     /* the game key being warmed (under w_lock) */
static char w_cut_key[48]; /* a warm stopped mid-way by hand-over (under w_lock): pending until a device of its fp finished it */
static uint64_t w_cut_fp;
static unsigned w_cut_dev;  /* the device finishing it now (0: none yet, or the last one went before finishing it) */
static unsigned w_cut_gone; /* the last device that went before finishing it (for the take-over line) */
static int w_launch;   /* the current key's request came from the launch tap ('<key> launch'): 2 threads at nice 19 (atomic) */
int vkb_warm_launch(void) { return __atomic_load_n(&w_launch, __ATOMIC_ACQUIRE); }

/* the page warm for players. A player's server is a separate process only a session starts and stops (the in-app server
 * is a test override), so with no session there was no server to warm. The app starts the server with --warm-only on its own socket
 * from the game's page (or on charging): it warms the request, saves the warm file and exits once nothing is left for
 * VKBRIDGE_WARM_ONLY_IDLE_S (10). SIGUSR1 (page left unplugged, a session starting) stops the warm between two creates, its device
 * ends (the warm file saved: the session's server takes it in at the game's start), then a warm-only server exits. A SIGTERM would
 * end the process at once and lose the warm. */
static int w_only;
static volatile sig_atomic_t w_sigstop;
void vkb_warm_set_only(int on) { w_only = on; }
int vkb_warm_app_stop(void) { return w_sigstop != 0; }
void vkb_warm_signal_stop(void)
{
    w_sigstop = 1;
    __atomic_store_n(&w_stop, 1, __ATOMIC_RELEASE);
}

static void warm_only_exit(const char *what)
{
    VKB_INFO("warm-only: %s: exiting", what);
    fflush(NULL);
    _exit(0);
}

static int is_warm_key(const char *pkey)
{
    pthread_mutex_lock(&w_lock);
    int same = w_key[0] && !strcmp(pkey, w_key);
    pthread_mutex_unlock(&w_lock);
    return same;
}

/* W2: only a program that is a game stops the warm replay. A program with no game key (Steam's client, a launcher
 * helper) leaves it running; the warm replay's own game leaves it running too: its device's cache open hands the warm file over
 * (vkb_warm_handover), so the time until then (Steam, the launcher, the game's own start) is all head start. */
void vkb_warm_client_hello(const char *pkey)
{
    if (!pkey || !pkey[0] || vkb_pkey_warm_game_len(pkey)) return; /* no game key, or our own */
    if (!__atomic_load_n(&w_running, __ATOMIC_ACQUIRE) || is_warm_key(pkey)) return;
    __atomic_store_n(&w_stop, 1, __ATOMIC_RELEASE);
}

int vkb_warm_running_key(const char *key) { return key && __atomic_load_n(&w_running, __ATOMIC_ACQUIRE) && is_warm_key(key); }
int vkb_warm_stopping(void) { return __atomic_load_n(&w_stop, __ATOMIC_ACQUIRE); }
int vkb_warm_handing_over(void) { return __atomic_load_n(&w_handing, __ATOMIC_ACQUIRE); }

/* W3: the game's device opens its pipeline cache (server_pcache.c) while its own warm replay runs: the replay stops
 * between two creates (<= one compile in flight), its device goes (the warm file saved), and only then the game's cache is read,
 * so this start takes the warm file in (not the next one). Waits VKBRIDGE_WARM_HANDOVER_MS at most (default 5000). */
void vkb_warm_handover(const char *key, unsigned dev_id, uint64_t dfp)
{
    if (!key || !key[0] || !__atomic_load_n(&w_running, __ATOMIC_ACQUIRE) || !is_warm_key(key)) return;
    const char *e = vkb_srv_env_global("VKBRIDGE_WARM_HANDOVER_MS");
    long max_ms = e && *e ? atol(e) : 5000;
    double t0 = now_s();
    __atomic_store_n(&w_handing, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&w_stop, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&w_saved, __ATOMIC_ACQUIRE) && (now_s() - t0) * 1000 < max_ms) usleep(10 * 1000);
    if (__atomic_load_n(&w_saved, __ATOMIC_ACQUIRE))
        VKB_INFO("warm: %s: handed over to device %u in %.0f ms (the warm file saved: this start takes it in)", key, dev_id, (now_s() - t0) * 1000);
    else {
        pthread_mutex_lock(&w_lock);
        snprintf(w_cut_key, sizeof(w_cut_key), "%s", key);
        w_cut_fp = dfp;
        w_cut_dev = w_cut_gone = 0;
        pthread_mutex_unlock(&w_lock);
        VKB_INFO("warm: %s: hand-over to device %u: the warm file not saved within %ld ms (VKBRIDGE_WARM_HANDOVER_MS): taken in at the next start",
                 key, dev_id, max_ms);
    }
}

/* RE4 / vkd3d games make short-lived devices before the real one: the device that took the hand-over may go within a second.
 * The hand-over stays pending (key + fp) until a device of that fp finished it; a device that goes before finishing gives it back
 * (vkb_warm_cut_end) and the next device of the same program (fp) takes it over. 1: this device finishes it now. */
int vkb_warm_take_cut(const char *key, uint64_t fp, unsigned dev_id)
{
    if (!key || !key[0]) return 0;
    int hit = 0;
    unsigned from = 0;
    pthread_mutex_lock(&w_lock);
    if (w_cut_key[0] && !strcmp(w_cut_key, key) && (w_cut_fp == fp || w_cut_fp == (fp ^ (3ull << 56))) &&
        (!w_cut_dev || w_cut_dev == dev_id)) {
        w_cut_dev = dev_id;
        from = w_cut_gone;
        hit = 1;
    }
    pthread_mutex_unlock(&w_lock);
    if (hit && from)
        VKB_INFO("warm: %s: the pending hand-over taken over by device %u (device %u went before finishing it)", key, dev_id, from);
    return hit;
}

/* a device finishing a warm it took in another way (a --warm-only server's partial warm file) holds it the same way */
void vkb_warm_cut_hold(const char *key, uint64_t fp, unsigned dev_id)
{
    if (!key || !key[0]) return;
    pthread_mutex_lock(&w_lock);
    if (!w_cut_key[0] || strcmp(w_cut_key, key) || !w_cut_dev) {
        snprintf(w_cut_key, sizeof(w_cut_key), "%s", key);
        w_cut_fp = fp;
        w_cut_dev = dev_id;
        w_cut_gone = 0;
    }
    pthread_mutex_unlock(&w_lock);
}

/* the holding device ends: finished (all made, or a stop for good) = the hand-over is over; else it stays pending for the next
 * device of the same fp. 1: it stays pending */
int vkb_warm_cut_end(const char *key, uint64_t fp, unsigned dev_id, int finished)
{
    if (!key || !key[0]) return 0;
    int pend = 0;
    pthread_mutex_lock(&w_lock);
    if (w_cut_key[0] && !strcmp(w_cut_key, key) && (w_cut_fp == fp || w_cut_fp == (fp ^ (3ull << 56))) && w_cut_dev == dev_id) {
        w_cut_dev = 0;
        if (finished)
            w_cut_key[0] = 0, w_cut_fp = 0, w_cut_gone = 0;
        else
            w_cut_gone = dev_id, pend = 1;
    }
    pthread_mutex_unlock(&w_lock);
    return pend;
}

/* ER on a G720: Wine's explorer.exe says hello under the game's tag ~3 s before the game and makes a device
 * of another engine (fp 0cb59522, translator 0): it took ER's seed and the warm file. The warm device writes its recipe fingerprint to
 * '<cache dir>/<key>.warm.fp'; a device of the key gets the hand-over and the warm file only with that fp (no file: as before). */
void vkb_warm_note_fp(const char *dir, const char *key, uint64_t fp)
{
    char p[600], tmp[640];
    snprintf(p, sizeof(p), "%s/%s.warm.fp", dir, key);
    snprintf(tmp, sizeof(tmp), "%s.%d.tmp", p, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    int ok = fprintf(f, "%016llx\n", (unsigned long long)fp) > 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, p) != 0) unlink(tmp);
}

int vkb_warm_fp_ok(const char *dir, const char *key, uint64_t fp, uint64_t *want)
{
    char p[600];
    snprintf(p, sizeof(p), "%s/%s.warm.fp", dir, key);
    FILE *f = fopen(p, "r");
    if (!f) return 1;
    unsigned long long w = 0;
    int got = fscanf(f, "%llx", &w) == 1;
    fclose(f);
    if (want) *want = w;
    return !got || w == fp;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int key_ok(const char *k)
{
    if (!*k || strlen(k) > 40) return 0;
    for (const char *c = k; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-' || *c == '.')) return 0;
    return 1;
}

/* the device's pipeline creates a '.vkrcp.dev' holds (its header), 0 when it cannot be read */
static uint64_t dev_creates(int dfd, const char *nm)
{
    int fd = openat(dfd, nm, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char h[16];
    uint64_t n = 0;
    if (read(fd, h, sizeof(h)) == (ssize_t)sizeof(h) && (!memcmp(h, WARM_MAGIC, 8) || !memcmp(h, WARM_MAGIC1, 8))) memcpy(&n, h + 8, 8);
    close(fd);
    return n;
}

/* the newest <dir>/<key>-*.vkrcp.dev whose device made pipelines; one of a device that made none only when there is no other. A game
 * makes one file per program (fingerprint): RE3 starts a vkd3d probe device of 0 pipelines beside the DXVK device that draws, and the
 * probe's file is written again at each of its ends while the drawing device's only after a session at least as long as its best
 * (server_recipe_layer.c dev_write, which marks it last played otherwise): the newest file alone was the probe's, 0 pipelines warmed. */
static int find_dev(const char *dir, const char *key, char *out, size_t cap)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    size_t kl = strlen(key);
    struct timespec best = {0, 0};
    int found = 0, best_made = 0;
    for (struct dirent *de; (de = readdir(d));) {
        const char *nm = de->d_name;
        size_t len = strlen(nm);
        if (len < kl + 11 || strncmp(nm, key, kl) || nm[kl] != '-' || strcmp(nm + len - 10, ".vkrcp.dev")) continue;
        struct stat st;
        if (fstatat(dirfd(d), nm, &st, 0) != 0 || !S_ISREG(st.st_mode)) continue;
        const int made = dev_creates(dirfd(d), nm) > 0;
        const int newer = st.st_mtim.tv_sec > best.tv_sec || (st.st_mtim.tv_sec == best.tv_sec && st.st_mtim.tv_nsec > best.tv_nsec);
        if (!found || made > best_made || (made == best_made && newer)) {
            best = st.st_mtim;
            best_made = made;
            snprintf(out, cap, "%s/%s", dir, nm);
            found = 1;
        }
    }
    closedir(d);
    return found;
}

typedef struct warm_dev {
    uint8_t *buf;
    size_t len;
    const uint8_t *dev, *inst;
    uint32_t dev_len, inst_len;
    uint64_t creates, xd, xv;
} warm_dev;

static const char *read_dev(const char *path, warm_dev *w)
{
    memset(w, 0, sizeof(*w));
    FILE *f = fopen(path, "rb");
    if (!f) return "it cannot be read";
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || st.st_size < 20 || st.st_size > (16 << 20)) {
        fclose(f);
        return "its size is wrong";
    }
    w->len = (size_t)st.st_size;
    w->buf = malloc(w->len);
    int ok = w->buf && fread(w->buf, 1, w->len, f) == w->len;
    fclose(f);
    if (!ok) return "it cannot be read";
    if (!memcmp(w->buf, WARM_MAGIC1, 8)) return "written by an earlier build (no instance create info): the game's next session writes it again";
    if (memcmp(w->buf, WARM_MAGIC, 8)) return "not a device create info file";
    size_t o = 8;
    memcpy(&w->creates, w->buf + o, 8), o += 8;
    memcpy(&w->dev_len, w->buf + o, 4), o += 4;
    if (!w->dev_len || w->dev_len > w->len - o) return "cut short";
    w->dev = w->buf + o, o += w->dev_len;
    if (w->len - o < 4) return "cut short";
    memcpy(&w->inst_len, w->buf + o, 4), o += 4;
    if (!w->inst_len) return "no instance create info in it";
    if (w->inst_len > w->len - o) return "cut short";
    w->inst = w->buf + o, o += w->inst_len;
    if (w->len - o < 16) return "cut short";
    memcpy(&w->xd, w->buf + o, 8), o += 8;
    memcpy(&w->xv, w->buf + o, 8);
    return NULL;
}

/* one request on our own socket, its reply in *rep (the caller frees) */
static int call(int fd, uint32_t cmd, uint32_t table, const vkb_enc *e, uint8_t **rep, size_t *rcap, size_t *rlen)
{
    vkb_msg_hdr h = {VKB_MAGIC, (uint32_t)e->len, cmd, table, 0, 0, 0, 0};
    if (e->oom || vkb_send_msg(fd, &h, e->buf, NULL, 0) < 0) return -1;
    vkb_msg_hdr rh;
    int fds[VKB_MAX_FDS], nfds = 0;
    if (vkb_recv_msg(fd, &rh, rep, rcap, fds, &nfds) < 0) return -1;
    for (int i = 0; i < nfds; i++) close(fds[i]);
    if (rh.cmd != 0) return -1; /* not run (a bad message) */
    *rlen = rh.size;
    return 0;
}

/* the physical device the recipe was recorded on (the file name's <vendor>-<device>), else the first */
static VkPhysicalDevice pick_pd(vkb_srv_table *inst, const char *devpath)
{
    uint32_t n = 0;
    if (!inst || !inst->real.vkEnumeratePhysicalDevices || inst->real.vkEnumeratePhysicalDevices(inst->instance, &n, NULL) != VK_SUCCESS || !n)
        return VK_NULL_HANDLE;
    VkPhysicalDevice pds[16];
    if (n > 16) n = 16;
    if (inst->real.vkEnumeratePhysicalDevices(inst->instance, &n, pds) < 0 || !n) return VK_NULL_HANDLE;
    unsigned vid = 0, did = 0;
    const char *e = strstr(devpath, ".vkrcp.dev");
    const char *q = e;
    for (int dashes = 0; q && q > devpath && dashes < 2; q--)
        if (q[-1] == '-') dashes++;
    if (q && sscanf(q, "%x-%x.vkrcp.dev", &vid, &did) == 2) {
        for (uint32_t i = 0; i < n; i++) {
            VkPhysicalDeviceProperties p;
            inst->real.vkGetPhysicalDeviceProperties(pds[i], &p);
            if (p.vendorID == vid && p.deviceID == did) return pds[i];
        }
    }
    return pds[0];
}

static void warm_one(const char *dir, const char *key)
{
    char devpath[600], why[200] = "";
    double t0 = now_s();
    char seeds[600];
    snprintf(seeds, sizeof(seeds), "%s/seeds", dir);
    if (!find_dev(dir, key, devpath, sizeof(devpath)) && !find_dev(seeds, key, devpath, sizeof(devpath))) { /* a shipped seed */
        VKB_INFO("warm: %s: failed (no '%s-*.vkrcp.dev' and no seed: the game has not run with a recipe since this build)", key, key);
        return;
    }
    warm_dev w;
    const char *bad = read_dev(devpath, &w);
    if (bad) {
        VKB_INFO("warm: %s: failed (%s: %s)", key, devpath, bad);
        free(w.buf);
        return;
    }
    vkb_arena a = {0};
    vkb_dec d;
    VkInstanceCreateInfo ici;
    VkDeviceCreateInfo dci;
    memset(&ici, 0, sizeof(ici));
    memset(&dci, 0, sizeof(dci));
    vkb_dec_init(&d, w.inst, w.inst_len, &a, NULL, 0);
    vkb_dec_VkInstanceCreateInfo(&d, &ici);
    int derr = d.err;
    vkb_dec_init(&d, w.dev, w.dev_len, &a, NULL, 0);
    vkb_dec_VkDeviceCreateInfo(&d, &dci);
    derr |= d.err;
    int fd = -1;
    uint8_t *rep = NULL;
    size_t rcap = 0, rlen = 0;
    vkb_enc e;
    vkb_enc_init(&e);
    uint32_t inst_id = 0, dev_id = 0;
    uint64_t inst_h = 0, dev_h = 0;
    if (derr) {
        snprintf(why, sizeof(why), "the create infos in %s do not decode", devpath);
        goto out;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", w_sock);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        snprintf(why, sizeof(why), "cannot connect to %s: %s", w_sock, strerror(errno));
        goto out;
    }
    /* hello: the game's key with ".warm" and its translator ids (the recipe's fingerprint) */
    char comm[128];
    snprintf(comm, sizeof(comm), "mbwarm@%s.warm#x%016llx.%016llx", key, (unsigned long long)w.xd, (unsigned long long)w.xv);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    vkb_enc_u64(&e, VKB_PROTOCOL_HASH);
    vkb_enc_u64(&e, ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec ^ ((uint64_t)getpid() << 16) ^ 0x5741524dull);
    vkb_enc_u32(&e, (uint32_t)getpid());
    vkb_enc_str(&e, comm);
    if (call(fd, VKB_CMD_vkbHello, 0, &e, &rep, &rcap, &rlen) < 0) {
        snprintf(why, sizeof(why), "hello refused");
        goto out;
    }
    vkb_dec_init(&d, rep, rlen, &a, NULL, 0);
    uint64_t hh = vkb_dec_u64(&d);
    if (d.err || hh != VKB_PROTOCOL_HASH || vkb_dec_u32(&d) != 1) {
        snprintf(why, sizeof(why), "hello refused");
        goto out;
    }
    vkb_enc_reset(&e);
    vkb_enc_u8(&e, 1);
    vkb_enc_VkInstanceCreateInfo(&e, &ici);
    vkb_enc_u8(&e, 1);
    if (call(fd, VKB_CMD_vkCreateInstance, 0, &e, &rep, &rcap, &rlen) < 0) {
        snprintf(why, sizeof(why), "vkCreateInstance not run");
        goto out;
    }
    vkb_dec_init(&d, rep, rlen, &a, NULL, 0);
    VkResult vr = (VkResult)vkb_dec_u32(&d);
    inst_h = vkb_dec_u64(&d);
    inst_id = vkb_dec_u32(&d);
    if (d.err || vr != VK_SUCCESS || !inst_id) {
        snprintf(why, sizeof(why), "vkCreateInstance failed (%d)", (int)vr);
        inst_id = 0;
        goto out;
    }
    VkPhysicalDevice pd = pick_pd(vkb_table_get(inst_id), devpath);
    if (!pd) {
        snprintf(why, sizeof(why), "no physical device");
        goto out;
    }
    vkb_enc_reset(&e);
    vkb_enc_u64(&e, (uint64_t)(uintptr_t)pd);
    vkb_enc_u8(&e, 1);
    vkb_enc_VkDeviceCreateInfo(&e, &dci);
    vkb_enc_u8(&e, 1);
    if (call(fd, VKB_CMD_vkCreateDevice, inst_id, &e, &rep, &rcap, &rlen) < 0) {
        snprintf(why, sizeof(why), "vkCreateDevice not run");
        goto out;
    }
    vkb_dec_init(&d, rep, rlen, &a, NULL, 0);
    vr = (VkResult)vkb_dec_u32(&d);
    dev_h = vkb_dec_u64(&d);
    dev_id = vkb_dec_u32(&d);
    if (d.err || vr != VK_SUCCESS || !dev_id) {
        snprintf(why, sizeof(why), "vkCreateDevice failed (%d)", (int)vr);
        dev_id = 0;
        goto out;
    }
    VKB_INFO("warm: %s: start (recipe %.*s, device %u; the game's create infos from %s: %u + %u bytes, written by a device of %llu creates)", key,
             (int)(strlen(devpath) - 4), devpath, dev_id, devpath, w.inst_len, w.dev_len, (unsigned long long)w.creates);
    vkb_srv_table *wt = vkb_table_get(dev_id);
    uint64_t warm_fp = wt ? vkb_recipe_dev_fp(wt) : 0;
    char sum[200];
    const char *ewhy = NULL;
    int res;
    while ((res = vkb_recipe_replay_result(vkb_table_get(dev_id), sum, sizeof(sum), &ewhy)) == 0) usleep(50 * 1000);
    vkb_enc_reset(&e);
    vkb_enc_u64(&e, dev_h);
    call(fd, VKB_CMD_vkDestroyDevice, dev_id, &e, &rep, &rcap, &rlen); /* its warm file saved */
    dev_id = 0;
    vkb_recipe_warm_list_write();
    if (res > 0 && ewhy && !strcmp(ewhy, "the game started: handed over")) {
        pthread_mutex_lock(&w_lock);
        snprintf(w_cut_key, sizeof(w_cut_key), "%s", key);
        w_cut_fp = warm_fp;
        w_cut_dev = w_cut_gone = 0;
        pthread_mutex_unlock(&w_lock);
    }
    if (res < 0) {
        snprintf(why, sizeof(why), "%s", sum);
        goto out;
    }
    if (ewhy)
        VKB_INFO("warm: %s: stopped (%s) in %.1f s: %s", key, ewhy, now_s() - t0, sum);
    else
        VKB_INFO("warm: %s: done in %.1f s: %s", key, now_s() - t0, sum);
out:
    if (why[0]) VKB_INFO("warm: %s: failed (%s) after %.1f s", key, why, now_s() - t0);
    if (fd >= 0 && dev_id) {
        vkb_enc_reset(&e);
        vkb_enc_u64(&e, dev_h);
        call(fd, VKB_CMD_vkDestroyDevice, dev_id, &e, &rep, &rcap, &rlen);
    }
    if (fd >= 0 && inst_id) {
        vkb_enc_reset(&e);
        vkb_enc_u64(&e, inst_h);
        call(fd, VKB_CMD_vkDestroyInstance, inst_id, &e, &rep, &rcap, &rlen);
    }
    if (fd >= 0) close(fd);
    vkb_enc_free(&e);
    free(rep);
    vkb_arena_free(&a);
    free(w.buf);
}

static void *warm_main(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "vkb-warm");
    double idle_since = now_s();
    if (w_only) {
        const char *e = vkb_srv_env_global("VKBRIDGE_WARM_ONLY_IDLE_S");
        VKB_INFO("warm-only: this server only warms '<cache dir>/warm' requests and exits %ld s after the last one",
                 e && *e ? atol(e) : 10L);
    }
    for (;;) {
        sleep(WARM_POLL_S);
        if (w_only && w_sigstop) warm_only_exit("stop asked (SIGUSR1) with no warm running");
        const char *dir = vkb_pcache_dir();
        if (!dir) continue;
        char req[600];
        snprintf(req, sizeof(req), "%s/warm", dir);
        FILE *f = fopen(req, "r");
        if (!f) {
            if (w_only) {
                const char *e = vkb_srv_env_global("VKBRIDGE_WARM_ONLY_IDLE_S");
                long idle = e && *e ? atol(e) : 10;
                if (now_s() - idle_since >= (double)idle) {
                    char what[96];
                    snprintf(what, sizeof(what), "nothing left to warm (idle %ld s)", idle);
                    warm_only_exit(what);
                }
            }
            continue;
        }
        char keys[WARM_KEYS_MAX][48];
        int launch[WARM_KEYS_MAX];
        int n = 0;
        char line[128];
        while (n < WARM_KEYS_MAX && fgets(line, sizeof(line), f)) {
            size_t kl = strcspn(line, "\r\n \t");
            int la = !strncmp(line + kl, " launch", 7); /* '<key> launch' (the launch tap); an old server reads the key alone */
            line[kl] = 0;
            if (key_ok(line)) launch[n] = la, snprintf(keys[n++], sizeof(keys[0]), "%s", line);
        }
        fclose(f);
        unlink(req); /* taken: a new request is a new file */
        __atomic_store_n(&w_stop, w_sigstop ? 1 : 0, __ATOMIC_RELEASE); /* a SIGUSR1 before the request was read still stops it */
        __atomic_store_n(&w_handing, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&w_saved, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&w_running, 1, __ATOMIC_RELEASE);
        for (int i = 0; i < n && !vkb_warm_stopping(); i++) {
            pthread_mutex_lock(&w_lock);
            snprintf(w_key, sizeof(w_key), "%s", keys[i]);
            if (w_cut_key[0] && !strcmp(w_cut_key, keys[i])) w_cut_key[0] = 0, w_cut_fp = 0, w_cut_dev = w_cut_gone = 0;
            pthread_mutex_unlock(&w_lock);
            __atomic_store_n(&w_saved, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&w_launch, launch[i], __ATOMIC_RELEASE);
            unsigned live_id = vkb_recipe_key_live(dir, keys[i]);
            if (live_id) /* never a second warm beside the running game (the page's warm handed over, then the launch tap's request) */
                VKB_INFO("warm: %s: skipped (the game's own device %u is running)", keys[i], live_id);
            else
                warm_one(dir, keys[i]);
            __atomic_store_n(&w_launch, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&w_saved, 1, __ATOMIC_RELEASE); /* its device is gone: the warm file saved */
            pthread_mutex_lock(&w_lock);
            w_key[0] = 0;
            pthread_mutex_unlock(&w_lock);
        }
        if (vkb_warm_stopping() && n)
            VKB_INFO("warm: the rest of the request left for later (%s)", w_sigstop ? "the app stopped the warm" : "a game started");
        __atomic_store_n(&w_running, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&w_handing, 0, __ATOMIC_RELEASE);
        if (w_sigstop) {
            if (w_only) warm_only_exit("stop asked (SIGUSR1): the warm stopped, its warm file saved");
            VKB_INFO("warm: stop asked (SIGUSR1): the warm stopped, its warm file saved");
            w_sigstop = 0;
        }
        idle_since = now_s();
    }
    return NULL;
}

void vkb_warm_start(const char *sock_path)
{
    const char *off = vkb_srv_env_global("VKBRIDGE_WARM");
    if (off && !strcmp(off, "0")) return;
    if (!sock_path || strlen(sock_path) >= sizeof(w_sock) || strlen(sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) return;
    snprintf(w_sock, sizeof(w_sock), "%s", sock_path);
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, warm_main, NULL) != 0) VKB_WARN("warm: no thread");
    pthread_attr_destroy(&at);
}
