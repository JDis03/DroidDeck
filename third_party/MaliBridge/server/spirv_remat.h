/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * remat: a descriptor (image, sampler) loaded from a descriptor array inside a loop and used where the loop is left gets
 * its access chain and load made again in the block that uses it.
 *
 * Mali's compiler (G720 r44p1, G925 r49p1) faults compiling such a shader: Silent Hill 2's compute shaders (vkd3d-proton)
 * crashed vkCreateComputePipelines three times in a row on a Mali-G925 tablet (signal 11, address 0x40, libGLES_mali.so), the
 * device was poisoned and the game could make no more pipelines. Reduced with spirv-reduce on the S10+ (a shell probe, the
 * same fault): a sampler loaded from a runtime descriptor array in a loop's body, used by OpSampledImage in the loop's break
 * path. A load moved into the using block compiles; a second load through the SAME access chain still crashes; a new access
 * chain and load in the using block compile (and the three SH2 shaders with it: 36 / 137 / 139 ms).
 *
 * "In the loop" is the loop's cycle: the blocks from which its continue target is reached without passing its merge block.
 * A use in a block outside the cycle of a loop whose cycle holds the load (and not in an OpPhi) is given its own chain and
 * load, right before it. Uses taken: OpSampledImage (image, sampler), the image operand of OpImage* sampling, fetch, gather,
 * read, query and OpImage, and OpImageWrite's image. A module without such a use is left as it is (0).
 */
#ifndef VKB_SPIRV_REMAT_H
#define VKB_SPIRV_REMAT_H

#include <stddef.h>
#include <stdint.h>

/* 1: rewritten (*out malloc'd, *out_size bytes, *uses re-made), 0: nothing to do, -1: not possible (*why). */
int vkb_spv_remat(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *uses, const char **why);

#endif
