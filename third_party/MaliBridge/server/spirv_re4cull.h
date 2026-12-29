/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * re4cull (DIAG, VKBRIDGE_RE4_CULL_ALL, off by default): Resident Evil 4 (remake)'s GPU culling chain undone in steps, to show on a
 * device which step leaves the floor out (Mali-G925 r49p1: a bridge / floor missing, 93 of 116 G-buffer indexed-indirect draws with
 * a GPU count of 0, from a frame capture). The chain, read from the game's SPIR-V:
 *   1. frustum (compute h-9dc8ad46702bd9de): per object, a state word at its draw record's InstanceCount: 1 camera inside the box,
 *      2 smaller than a pixel, 0 = in the frustum (tested next) or outside it;
 *   2. occlusion (graphics, a 128x64 multisampled D32 depth of a few occluder meshes, then a box per object, depth test >=, no depth
 *      write; fragment h-50cdcdb234d957ca / h-de5c2ffb09202fe5 with EarlyFragmentTests writes 1 at the object's InstanceCount): a box
 *      that passes the depth test anywhere marks its object visible;
 *   3. compaction (compute h-ac1b68f8bb1534de): keeps the records whose InstanceCount bit 0 is set (OpBitwiseAnd x, 1), merges
 *      contiguous 768-index clusters, writes the draw records and the indirect COUNT the G-buffer and depth prepass draw with.
 * Modes (one per launch):
 *   1  the compaction's visibility test made true (its single OpBitwiseAnd with the constant 1 takes 1 for both operands): every
 *      record is kept, steps 1 and 2 are undone; the floor back = RE4's culling chain is the cause.
 *   2  the occlusion fragment shaders lose OpExecutionMode EarlyFragmentTests: with a storage write and no early tests, Vulkan runs
 *      the shader before the depth test, so every box on screen marks its object (step 2 undone, steps 1 and 3 as the game made them);
 *      the floor back with 2 = the occlusion step (occluder depth, box, MSAA depth test) is where it goes wrong.
 * Only modules named by the game's own code hash (vkb_spv_app_hash, the capture's h- name) are touched: VKBRIDGE_RE4_CULL_CS /
 * VKBRIDGE_RE4_CULL_FS replace the built-in lists (host tests). A listed module without the pattern is left (counted, why logged).
 */
#ifndef VKB_SPIRV_RE4CULL_H
#define VKB_SPIRV_RE4CULL_H

#include <stddef.h>
#include <stdint.h>

enum {
    VKB_RE4CULL_KEEP_ALL = 1, /* compaction: visibility test true */
    VKB_RE4CULL_NO_EARLY = 2, /* occlusion fragment shaders: EarlyFragmentTests removed */
};

/* Mode 1 on a compute module: the one OpBitwiseAnd of a 32-bit integer with the constant 1 gets the constant for both operands.
 * Mode 2 on a fragment module: OpExecutionMode EarlyFragmentTests removed.
 * Returns new code (malloc, *out_size bytes) or NULL: not that kind of module, no pattern / more than one candidate (*why says
 * which), or already done (*why = "already"). */
uint32_t *vkb_re4cull_rewrite(const uint32_t *code, size_t size, int mode, size_t *out_size, const char **why);

/* The built-in lists (the app hashes seen in RE4's capture on the G925) */
#define VKB_RE4CULL_CS_DEFAULT "ac1b68f8bb1534de"
#define VKB_RE4CULL_FS_DEFAULT "50cdcdb234d957ca,de5c2ffb09202fe5"

#endif
