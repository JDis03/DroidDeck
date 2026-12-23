/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The exit trail: the last requests of a process that goes away with a device still alive, and
 * the last one the bridge or the driver refused.
 *
 * Why: a game that closes by itself before its first frame leaves the bridge log with nothing but
 * "process N exited without destroying device M" (a player's RE3 on a Mali-G615, 2026-11-03: re3.exe
 * made its vkd3d-proton device, five buffers, a surface, and was gone 1.5 s later). Whether a
 * refused call ended it, or the program gave up on its own, could only be guessed. Now the server
 * says, at that exit: what the process asked for last (newest last, how long before it went, the
 * VkResult of each call that returns one) and the last request of its whole life that failed
 * (a negative VkResult or a request the server could not run), or that none did.
 *
 * Cost: each connection keeps its own ring (no lock, no atomic), filled after a request ran, with
 * the coarse clock run_request reads anyway; a process's rings are merged when its connections
 * close, by that clock: requests of different threads within a few ms of each other may be listed
 * in either order (each thread's own order is kept). Nothing is logged for a process that destroys its devices, or while it runs.
 * VKBRIDGE_EXIT_TRAIL=0 turns the ring off.
 */
#include "vkb_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int trail_on = -1; /* -1: not read yet */

int vkb_trail_enabled(void)
{
    int on = __atomic_load_n(&trail_on, __ATOMIC_RELAXED);
    if (on < 0) {
        const char *v = vkb_srv_env("VKBRIDGE_EXIT_TRAIL");
        on = !(v && (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false")));
        __atomic_store_n(&trail_on, on, __ATOMIC_RELAXED);
    }
    return on;
}

/* Results a program expects to see refused while it asks what the device can do: not failures. */
static int routine(int32_t vr)
{
    return vr == VK_ERROR_FORMAT_NOT_SUPPORTED;
}

void vkb_trail_note(vkb_trail *t, uint64_t ns, uint32_t cmd, uint32_t status, const void *reply, size_t reply_len)
{
    vkb_trail_ent *e = &t->e[t->n % VKB_TRAIL_N];
    e->ns = ns;
    e->cmd = (uint16_t)cmd;
    e->status = (uint8_t)(status > 255 ? 255 : status);
    e->has_vr = 0;
    e->vr = 0;
    if (status == VKB_ST_OK && cmd < VKB_CMD_COUNT && vkb_cmd_result[cmd] && reply_len >= sizeof(int32_t)) {
        memcpy(&e->vr, reply, sizeof(int32_t));
        e->has_vr = 1;
    }
    t->n++;
    if (status != VKB_ST_OK || (e->has_vr && e->vr < 0 && !routine(e->vr))) {
        t->fail = *e;
        t->has_fail = 1;
        t->nfail++;
    }
}

/* The entries of a ring, oldest first; how many. */
static uint32_t entries(const vkb_trail *t, vkb_trail_ent *out)
{
    uint32_t k = t->n < VKB_TRAIL_N ? t->n : VKB_TRAIL_N;
    uint32_t first = t->n - k;
    for (uint32_t i = 0; i < k; i++) out[i] = t->e[(first + i) % VKB_TRAIL_N];
    return k;
}

void vkb_trail_merge(vkb_trail *into, const vkb_trail *from)
{
    if (!from->n) return;
    vkb_trail_ent a[VKB_TRAIL_N], b[VKB_TRAIL_N], m[2 * VKB_TRAIL_N];
    uint32_t na = entries(into, a), nb = entries(from, b), i = 0, j = 0, n = 0;
    while (i < na || j < nb) /* by time; the same time keeps the order each ring had */
        m[n++] = (j >= nb || (i < na && a[i].ns <= b[j].ns)) ? a[i++] : b[j++];
    uint32_t keep = n < VKB_TRAIL_N ? n : VKB_TRAIL_N;
    for (uint32_t k = 0; k < keep; k++) into->e[k] = m[n - keep + k];
    into->n = keep;
    if (from->has_fail && (!into->has_fail || from->fail.ns >= into->fail.ns)) {
        into->fail = from->fail;
        into->has_fail = 1;
    }
    into->nfail += from->nfail;
}

const char *vkb_result_name(int32_t r)
{
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_EVENT_SET: return "VK_EVENT_SET";
    case VK_EVENT_RESET: return "VK_EVENT_RESET";
    case VK_INCOMPLETE: return "VK_INCOMPLETE";
    case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
    case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
    case VK_ERROR_UNKNOWN: return "VK_ERROR_UNKNOWN";
    case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
    case VK_ERROR_FRAGMENTATION: return "VK_ERROR_FRAGMENTATION";
    case VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS: return "VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS";
    case VK_PIPELINE_COMPILE_REQUIRED: return "VK_PIPELINE_COMPILE_REQUIRED";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    case VK_ERROR_INVALID_SHADER_NV: return "VK_ERROR_INVALID_SHADER_NV";
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
    default: return "VkResult";
    }
}

static void describe(char *buf, size_t cap, const vkb_trail_ent *e, uint64_t now)
{
    const char *name = e->cmd < VKB_CMD_COUNT && vkb_cmd_names[e->cmd] ? vkb_cmd_names[e->cmd] : "?";
    double ago = now > e->ns ? (double)(now - e->ns) / 1e9 : 0.0;
    if (e->status != VKB_ST_OK)
        snprintf(buf, cap, "%s (the server could not run it: status %u) %.1f s before it went", name, e->status, ago);
    else if (e->has_vr)
        snprintf(buf, cap, "%s -> %s (%d) %.1f s before it went", name, vkb_result_name(e->vr), e->vr, ago);
    else
        snprintf(buf, cap, "%s %.1f s before it went", name, ago);
}

/* Appends s to buf[*len..cap), cut with "..." when full; 0 once full. */
static int add(char *buf, size_t cap, size_t *len, const char *s)
{
    size_t n = strlen(s);
    if (*len + n + 4 >= cap) {
        if (*len + 4 < cap) memcpy(buf + *len, "...", 4), *len += 3;
        return 0;
    }
    memcpy(buf + *len, s, n + 1);
    *len += n;
    return 1;
}

void vkb_trail_format(const vkb_trail *t, uint64_t now, char *buf, size_t cap)
{
    vkb_trail_ent e[VKB_TRAIL_N];
    uint32_t n = entries(t, e);
    size_t len = 0;
    buf[0] = 0;
    for (uint32_t i = 0; i < n;) {
        /* runs of the same call with the same outcome: "vkCreateBuffer x5" */
        uint32_t j = i + 1;
        while (j < n && e[j].cmd == e[i].cmd && e[j].status == e[i].status && e[j].has_vr == e[i].has_vr && e[j].vr == e[i].vr) j++;
        const char *name = e[i].cmd < VKB_CMD_COUNT && vkb_cmd_names[e[i].cmd] ? vkb_cmd_names[e[i].cmd] : "?";
        char one[160], res[64] = "";
        if (e[i].status != VKB_ST_OK) snprintf(res, sizeof(res), " status %u", e[i].status);
        else if (e[i].has_vr && e[i].vr != VK_SUCCESS) snprintf(res, sizeof(res), " -> %s", vkb_result_name(e[i].vr));
        double ago = now > e[j - 1].ns ? (double)(now - e[j - 1].ns) / 1e9 : 0.0;
        if (j - i > 1) snprintf(one, sizeof(one), "%s%s%s x%u (-%.1f s)", i ? ", " : "", name, res, j - i, ago);
        else snprintf(one, sizeof(one), "%s%s%s (-%.1f s)", i ? ", " : "", name, res, ago);
        if (!add(buf, cap, &len, one)) break;
        i = j;
    }
}

static uint64_t now_coarse(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void vkb_trail_report(const vkb_srv_proc *p, uint32_t device_id)
{
    if (!vkb_trail_enabled() || !p->trail.n) return;
    uint64_t now = now_coarse();
    char list[1400];
    vkb_trail_format(&p->trail, now, list, sizeof(list));
    uint32_t shown = p->trail.n < VKB_TRAIL_N ? p->trail.n : VKB_TRAIL_N;
    VKB_INFO("exit trail: process %d (%s) went with device %u alive; its last %u requests, newest last: %s", p->pid,
             p->comm[0] ? p->comm : "?", device_id, shown, list);
    if (p->trail.has_fail) {
        char one[200];
        describe(one, sizeof(one), &p->trail.fail, now);
        VKB_WARN("exit trail: process %d (%s): its last refused request was %s (%u refused in all)", p->pid,
                 p->comm[0] ? p->comm : "?", one, p->trail.nfail);
    } else {
        VKB_INFO("exit trail: process %d (%s): none of its requests was refused by the bridge or the driver", p->pid,
                 p->comm[0] ? p->comm : "?");
    }
}
