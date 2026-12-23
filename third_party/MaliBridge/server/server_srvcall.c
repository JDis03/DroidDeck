/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * SRVCALL (2026-11-29): cheaper per-command work on the connection thread that replays a program's
 * command streams, with the same calls reaching the driver in the same order. Dark Souls III on a tablet (G925 r49p1, r6
 * server log): the DS3 connection thread ran 17-39 %% of a core while Samsung's skin-temperature policy caps every cluster's clock,
 * so CPU the bridge spends per call is clock headroom the game's main thread does not get. A host bench of a DXVK-shaped frame
 * (tests/srvcall_bench.c, the G925's emulation and errata set) put half of that thread's time in our code; the pieces below are
 * the ones whose result is exactly the old one:
 *   replay loop (server_conn.c)  command-id check from a table (was a strncmp of the name per command); the per-command call
 *                                record set field by field (was a 200-byte memset); the test-delay hook checked inline
 *   descriptor set names         lookups without the map's mutex (server_dsmap.c): a removal counter checked around a walk of
 *                                entries that stay the map's memory until the device ends (reused, never freed while it lives);
 *                                any doubt (a removal ran, a long walk, not found) takes the locked lookup as before
 *   errata pipeline info         the last pipelines' create-info records per thread (server_errata_cmd.c), valid while the
 *                                device's pipeline table is unchanged (a counter bumped at each create and destroy)
 *   emulation records            the per-thread command buffer record cache (server_emu_cmdstate.c), as VKBRIDGE_PERCALL_GATING=1
 *                                already had it
 *   lazy-pipeline count          a pipeline already counted as bound skips the count's global mutex (server_pcache.c)
 * VKBRIDGE_SRVCALL=0 (env, preset or <cache dir>/env, read at each vkCreateDevice): every path as before, for the device A/B.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <stdlib.h>
#include <string.h>

uint8_t vkb_srvcall_dev[VKB_MAX_TABLES];

void vkb_srvcall_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES) return;
    const char *v = vkb_srv_env("VKBRIDGE_SRVCALL");
    int on = !(v && v[0] == '0' && !v[1]);
    __atomic_store_n(&vkb_srvcall_dev[t->id], (uint8_t)on, __ATOMIC_RELEASE);
    VKB_INFO("device %u: server per-call fast paths %s (VKBRIDGE_SRVCALL%s)", t->id, on ? "on" : "off",
             on ? "=0 turns them off" : "=0 in effect");
}
