/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * robust_ssbo (DIAGNOSTIC first, VKBRIDGE_SPV_ROBUST_SSBO=1): robustBufferAccess2's read rule done in the shader.
 *
 * Mali drivers without VK_EXT_robustness2 (the G925 r49p1, the G720 r44p1, ...) get robustness2 from the bridge
 * (server_emu.c, VKB_EMU_ROBUSTNESS2): the app is told robustBufferAccess2 is there and the device gets core
 * robustBufferAccess instead. Core robustness keeps an out-of-range read from faulting but may return any value
 * from the buffer's memory; robustBufferAccess2 (and D3D12, which vkd3d-proton implements with it) returns 0. A
 * shader that indexes past a storage buffer descriptor's range on purpose, counting on 0 (Resident Evil 4's
 * material shaders: an out-of-range index 0x3FFFFFFC, then unchecked reads of two more raw buffers), reads a
 * neighbour's data instead, and a float from it becomes a descriptor heap index or an address (GPU faults at
 * 0x3f800000 = 1.0f; players' Resident Evil 3, Black Myth: Wukong, Tokyo Xtreme Racer on these GPUs).
 *
 * For every OpLoad of a scalar or vector through an access chain into the run-time array member of a storage
 * buffer block (StorageBuffer, or Uniform + BufferBlock), whether the block is one variable or an element of a
 * descriptor array:
 *     %raw = OpLoad %T %ptr                         (the load, unchanged but for its new result id)
 *     %len = OpArrayLength %uint %block <member>    (the elements the DESCRIPTOR's range holds)
 *     %ok  = OpULessThan %bool %index %len
 *     %r   = OpSelect %T %ok %raw %null             (%r = the load's old id: uses and decorations unchanged)
 * The load itself stays (core robustness keeps it safe); only its value is replaced. A NonUniform decoration of
 * the load is copied to %raw. Stores and atomics are left as they are (making them no-ops needs control flow).
 * A module the pass already rewrote carries OpModuleProcessed "mb-robust-ssbo" and is left alone, so a second run
 * changes nothing. New ids are numbered from the old bound in order: the output is a pure function of the input.
 */
#ifndef VKB_SPIRV_ROBUSTSSBO_H
#define VKB_SPIRV_ROBUSTSSBO_H

#include <stddef.h>
#include <stdint.h>

typedef struct vkb_robustssbo_stats {
    unsigned loads;        /* loads guarded */
    unsigned left_type;    /* loads through such chains left alone: not a scalar or vector (a struct, an array) */
    unsigned left_index;   /* left alone: the element index is not a 32-bit integer */
    unsigned stores;       /* stores through such chains (not changed; counted) */
} vkb_robustssbo_stats;

/* 1: rewritten (*out malloc'd, *out_size bytes), 0: nothing to do (nothing allocated), -1: not possible (*why). */
int vkb_spv_robust_ssbo(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, vkb_robustssbo_stats *st,
                        const char **why);

/* The same module without the guards (*guards: how many were taken out): for a shader the driver's compiler never finishes with them in
 * (server_guard.c FB_UNGUARD). Reads past the range are then the driver's again. 0: no guard in it. */
int vkb_spv_robust_ssbo_undo(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *guards, const char **why);

/* heap_clamp (H1, DIAGNOSTIC, VKBRIDGE_SPV_HEAP_CLAMP=1): every index into a run-time descriptor array (a bindless binding: images,
 * samplers, texel buffers, storage / uniform buffer blocks) goes through UMin(index, max[type]) first, max[type] = the largest
 * variable-count descriptorCount the device's set layouts declared for that descriptor type, minus 1 (the caller's table, indexed by
 * VkDescriptorType 0-10; 0 = unknown: that array is left). An index far past every heap (Monster Hunter Rise, DW Origins, Tekken 8,
 * Elden Ring, RE3/RE4: 0x10000000) then reads a slot inside the descriptor memory instead of faulting the GPU. Marked
 * OpModuleProcessed "mb-heap-clamp". */
typedef struct vkb_heapclamp_stats {
    unsigned clamped; /* access-chain indices clamped */
    unsigned left;    /* indices into run-time descriptor arrays left (no known maximum for the type, not a 32-bit index) */
} vkb_heapclamp_stats;

int vkb_spv_heap_clamp(const uint32_t *code, size_t size, const uint32_t max[11], uint32_t **out, size_t *out_size, vkb_heapclamp_stats *st,
                       const char **why);

/* robust_image (VKBRIDGE_SPV_ROBUST_IMAGE, off unless asked): robustImageAccess2's read rule done in the shader. After each
 * OpImageFetch (sampled images, texel buffers) and OpImageRead (storage images) of a scalar/vector result:
 *     %raw  = the read, unchanged but for its new result id
 *     %size = OpImageQuerySizeLod %coordtype %image %lod   (OpImageQuerySize for storage images, multisampled ones, texel buffers)
 *     %ok   = OpAll (OpULessThan %coord %size)              (unsigned: a negative coordinate is out too; scalar coords compare directly)
 *     %r    = OpSelect %T %ok %raw %null                     (%r = the read's old id)
 * Subpass data, reads with an offset operand and reads whose coordinate is not a 32-bit integer of the image's dimension count are
 * left alone (counted). OpImageWrite is left as it is. Marked OpModuleProcessed "mb-robust-image". Why: core robustImageAccess (all
 * the G925 r49p1 has) may return any texel of the image for a read past it; D3D12 (and robustImageAccess2) give 0. */
typedef struct vkb_robustimage_stats {
    unsigned reads;   /* reads guarded */
    unsigned left;    /* image reads left alone */
    unsigned writes;  /* OpImageWrite seen (not changed) */
} vkb_robustimage_stats;

int vkb_spv_robust_image(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, vkb_robustimage_stats *st, const char **why);

#endif
