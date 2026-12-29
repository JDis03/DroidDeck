/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The shared-memory guard (VKBRIDGE_WLS_GUARD, spirv_wlsguard.h) turned on for a game that needs it: a game whose GPU faults are the kind
 * it bounds (wlsauto_rule.h) is remembered, and its next start has the guard. A game that never faults pays nothing: the guard costs
 * time in some shaders, so it is not on for everyone. ON by default ( 12-08: costs nothing until a game faults that kind);
 * VKBRIDGE_WLS_AUTO=0 turns it off (nothing learned, nothing used).
 *
 * <cache dir>/wlsauto/<the game's key>: "driver=<vendor:device:version>" and "failed=<n>". Another driver: not used (a driver update may
 * fix it). The guard on and the same faults again: failed + 1 for that start; at 2 it is off for that game, and stays so on that driver.
 * A guarded start that never showed frames (no perf window with frames, server_perf.c) counts as failed too: "pending=1" is written
 * when a guarded process starts and cleared at its first window with frames; the next start that still finds it adds 1 to failed
 * (a guard that stops a game from starting must come off by itself, as the Performance Plus offer's no-frames undo).
 * VKBRIDGE_TEST_WLSAUTO_FRAMES=1 (host): a guarded process shows frames at its device's creation (the lavapipe check presents nothing).
 * VKBRIDGE_WLS_GUARD set to anything, by the player or a preset, wins: nothing is learned or used for that process.
 *
 * Which game: a fault line comes on a thread of the driver and names no device, so server_lostlog.c gives the processes that submitted in
 * the last second, overlays and the like left out. All of them must be one game, known here; else the line is not counted.
 * The counting is memory only (it may run inside a driver call); the file and the log line come from a thread of their own.
 * Host test: host/wlsauto_test.sh; VKBRIDGE_TEST_WLSAUTO_DRIVER=<text> is the driver's name in the file.
 */
#define _GNU_SOURCE
#include "vkb_server.h"
#include "wlsauto_rule.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PROCS 32
#define GIVE_UP 2u

typedef struct wa_proc {
    int pid;
    char key[48], driver[64], launch[48];
    vkb_wlsauto_tally tally;
    int guard, done, framed;
    unsigned failed;
} wa_proc;

int vkb_wlsauto_on; /* a process is counted: server_lostlog.c looks for the driver's fault addresses */
static wa_proc procs[PROCS];
static unsigned next_proc;
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER, file_lk = PTHREAD_MUTEX_INITIALIZER;

static int key_ok(const char *k)
{
    if (!k[0] || k[0] == '.') return 0;
    for (; *k; k++)
        if (!((*k >= 'a' && *k <= 'z') || (*k >= 'A' && *k <= 'Z') || (*k >= '0' && *k <= '9') || strchr("._-@", *k))) return 0;
    return 1;
}

static int path_of(const char *key, char *out, size_t cap, int make)
{
    const char *dir = vkb_pcache_dir();
    if (!dir) return 0;
    if (make) {
        snprintf(out, cap, "%s/wlsauto", dir);
        if (mkdir(out, 0700) && errno != EEXIST) return 0;
    }
    return (size_t)snprintf(out, cap, "%s/wlsauto/%s", dir, key) < cap;
}

/* 1: remembered on this driver (*failed set; *pending: its last guarded start showed no frames yet) */
static int load(const char *key, const char *driver, unsigned *failed, unsigned *pending, char launch[48])
{
    char path[800], line[160], d[64] = "";
    int have = 0;
    *pending = 0;
    launch[0] = 0;
    if (!path_of(key, path, sizeof(path), 0)) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "driver=", 7)) snprintf(d, sizeof(d), "%.63s", line + 7);
        else if (sscanf(line, "failed=%u", failed) == 1) have = 1;
        else if (!strncmp(line, "launch=", 7)) snprintf(launch, 48, "%.47s", line + 7);
        else sscanf(line, "pending=%u", pending);
    }
    fclose(f);
    return have && !strcmp(d, driver);
}

typedef struct wa_job {
    char key[48], driver[64];
    unsigned failed, pending;
    char launch[48];
    int guard, pid; /* pid: the state is read again at the write (a fault and a frames job may run in either order) */
    const char *why; /* NULL: a fault line's job; else the log line's reason (no frames, started guarded, frames shown) */
} wa_job;

static int write_file(wa_job *j)
{
    char path[800], tmp[820];
    int ok = 0;
    pthread_mutex_lock(&file_lk);
    wa_job now = *j;
    if (j->pid > 0) {
        pthread_mutex_lock(&lk);
        for (int i = 0; i < PROCS; i++)
            if (procs[i].pid == j->pid && !strcmp(procs[i].key, j->key) && !strcmp(procs[i].driver, j->driver)) {
                now.failed = procs[i].failed;
                snprintf(now.launch, sizeof(now.launch), "%s", procs[i].launch);
                now.pending = (unsigned)(procs[i].guard && !procs[i].framed && procs[i].failed < GIVE_UP);
                break;
            }
        pthread_mutex_unlock(&lk);
    }
    j = &now;
    if (path_of(j->key, path, sizeof(path), 1)) {
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE *f = fopen(tmp, "w");
        if (f) {
            int w = fprintf(f, "driver=%s\nfailed=%u\n%s", j->driver, j->failed, j->pending ? "pending=1\n" : "") > 0;
            if (w && j->pending && j->launch[0]) w = fprintf(f, "launch=%s\n", j->launch) > 0;
            ok = !fclose(f) && w && !rename(tmp, path);
            if (!ok) unlink(tmp);
        }
    }
    pthread_mutex_unlock(&file_lk);
    return ok;
}

static void *save(void *arg)
{
    wa_job *j = arg;
    int ok = write_file(j);
    if (j->why) { /* the frames bookkeeping: quiet unless it fails */
        if (!ok) VKB_WARN("wls_guard auto: %s: %s could not be saved", j->key, j->why);
    } else if (!ok) VKB_WARN("wls_guard auto: %s: its GPU faults are the kind the shared-memory guard bounds, but that could not be saved", j->key);
    else if (!j->guard)
        VKB_INFO("wls_guard auto: %s: its GPU faults are the kind the shared-memory guard bounds: on at its next start "
                 "(VKBRIDGE_WLS_GUARD=0 for the game: never)", j->key);
    else if (j->failed >= GIVE_UP)
        VKB_INFO("wls_guard auto: %s: the same GPU faults with the guard on, %u starts: off for it from its next start", j->key, j->failed);
    else VKB_INFO("wls_guard auto: %s: the same GPU faults with the guard on (start %u of %u before it is given up)", j->key, j->failed, GIVE_UP);
    free(j);
    return NULL;
}

static void save_async(wa_job *j)
{
    pthread_attr_t a;
    pthread_t th;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &a, save, j)) free(j);
    pthread_attr_destroy(&a);
}

/* VKBRIDGE_WLS_AUTO: unset or anything but 0 = on (the default) */
static int auto_on(void)
{
    const char *on = vkb_srv_env("VKBRIDGE_WLS_AUTO");
    return !on || strcmp(on, "0");
}

int vkb_wlsauto_device(vkb_srv_table *t, const VkPhysicalDeviceProperties *p)
{
    const char *td = getenv("VKBRIDGE_TEST_WLSAUTO_DRIVER");
    if (!auto_on() || !t->proc || t->proc->pid <= 0 || !key_ok(t->proc->pkey)) return 0;
    char driver[64];
    if (td && *td) snprintf(driver, sizeof(driver), "%.63s", td);
    else snprintf(driver, sizeof(driver), "%x:%x:%x", p->vendorID, p->deviceID, p->driverVersion);
    unsigned failed = 0, pending = 0;
    char was[48], launch[48] = "";
    int known = load(t->proc->pkey, driver, &failed, &pending, was);
    if (known) vkb_launch_id(t->proc->pid, launch, sizeof(launch)); /* a guarded start is a launch, not a process */
    wa_job *j = NULL;
    const char *nf = NULL; /* the line said for a guarded start that showed no frames */
    pthread_mutex_lock(&lk);
    wa_proc *r = NULL;
    for (int i = 0; i < PROCS && !r; i++)
        if (procs[i].pid == t->proc->pid && !strcmp(procs[i].key, t->proc->pkey) && !strcmp(procs[i].driver, driver)) r = &procs[i];
    if (!r) { /* a process's later devices do as its first */
        for (int i = 0; i < PROCS && !r; i++)
            if (procs[i].pid == t->proc->pid) r = &procs[i];
        if (!r) r = &procs[next_proc++ % PROCS];
        memset(r, 0, sizeof(*r));
        r->pid = t->proc->pid;
        snprintf(r->key, sizeof(r->key), "%s", t->proc->pkey);
        snprintf(r->driver, sizeof(r->driver), "%s", driver);
        if (known && pending && strcmp(was, launch) && failed < GIVE_UP) { /* its last guarded start never showed frames */
            failed++;
            nf = failed >= GIVE_UP ? "off for it from this start" : "counted";
        }
        r->failed = known ? failed : 0;
        r->guard = known && failed < GIVE_UP;
        r->done = known && failed >= GIVE_UP; /* given up: nothing more to learn on this driver */
        snprintf(r->launch, sizeof(r->launch), "%s", launch);
        if ((r->guard || nf) && (j = calloc(1, sizeof(*j)))) { /* pending until this start shows frames */
            snprintf(j->key, sizeof(j->key), "%s", r->key);
            snprintf(j->driver, sizeof(j->driver), "%s", r->driver);
            j->failed = r->failed, j->pending = (unsigned)r->guard, j->guard = r->guard;
            snprintf(j->launch, sizeof(j->launch), "%s", launch);
            j->why = "a guarded start";
        }
    }
    int guard = r->guard;
    pthread_mutex_unlock(&lk);
    if (nf) VKB_INFO("wls_guard auto: %s: its last start with the guard showed no frames: %s (start %u of %u before it is given up)",
                     t->proc->pkey, nf, failed, GIVE_UP);
    if (j) { /* written now, not on a thread: the start's own record must be there before the game can die */
        if (!write_file(j)) VKB_WARN("wls_guard auto: %s: a guarded start could not be saved", j->key);
        free(j);
    }
    __atomic_store_n(&vkb_wlsauto_on, 1, __ATOMIC_RELAXED);
    const char *tf = getenv("VKBRIDGE_TEST_WLSAUTO_FRAMES");
    if (guard && tf && !strcmp(tf, "1")) vkb_wlsauto_frames(t->proc->pid);
    return guard;
}

/* A perf window of pid with frames (server_perf.c): a guarded start that shows frames is no longer pending */
void vkb_wlsauto_frames(int pid)
{
    if (pid <= 0 || !__atomic_load_n(&vkb_wlsauto_on, __ATOMIC_RELAXED)) return;
    wa_job *j = NULL;
    pthread_mutex_lock(&lk);
    for (int i = 0; i < PROCS; i++) {
        wa_proc *r = &procs[i];
        if (r->pid != pid || !r->guard || r->framed) continue;
        r->framed = 1;
        if (!j && (j = calloc(1, sizeof(*j)))) {
            snprintf(j->key, sizeof(j->key), "%s", r->key);
            snprintf(j->driver, sizeof(j->driver), "%s", r->driver);
            j->failed = r->failed, j->pending = 0, j->guard = 1, j->pid = pid;
            j->why = "frames shown";
        }
    }
    pthread_mutex_unlock(&lk);
    if (j) save_async(j);
}

void vkb_wlsauto_fault(const int *pids, int n, uint64_t va, uint32_t status)
{
    wa_job *j = NULL;
    pthread_mutex_lock(&lk);
    wa_proc *r = NULL;
    int one = n > 0;
    for (int k = 0; k < n && one; k++) {
        wa_proc *f = NULL;
        for (int i = 0; i < PROCS && !f; i++)
            if (procs[i].pid == pids[k]) f = &procs[i];
        if (!f || (r && strcmp(f->key, r->key))) one = 0;
        else if (!r) r = f;
    }
    if (one && r && vkb_wlsauto_add(&r->tally, va, status) && !r->done && (j = calloc(1, sizeof(*j)))) {
        r->done = 1;
        if (r->guard) r->failed++;
        snprintf(j->key, sizeof(j->key), "%s", r->key);
        snprintf(j->driver, sizeof(j->driver), "%s", r->driver);
        j->failed = r->failed;
        j->guard = r->guard;
        j->pending = (unsigned)(r->guard && !r->framed && r->failed < GIVE_UP);
        j->pid = r->pid;
    }
    pthread_mutex_unlock(&lk);
    if (j) save_async(j);
}
