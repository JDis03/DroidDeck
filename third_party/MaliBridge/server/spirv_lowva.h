/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * lowva (a diagnosis probe, VKBRIDGE_RE8VA=count|guard, off by default): every write through a raw
 * device address (OpStore, OpAtomic*, OpCopyMemory* to a PhysicalStorageBuffer pointer) first tests
 * the address; below the limit (1 MiB unless set) it adds 1 to the module's counter, a uint at a
 * device address the server owns. guard: such a write is then skipped (an atomic's result is 0);
 * count: it is done anyway.
 *
 * Why: Mali GPUs fault on GPU writes at tiny addresses (Resident Evil Village: TRANSLATION_FAULT
 * Write at VA 0x4280, 0x20200, 0x89000 on a G615; WRITE bursts at 0x2d400..0xc3400 on a G925).
 * vkd3d-proton passes a D3D12 root UAV/CBV's GPU VA to the shader unchanged, and an unset one is 0
 * (bindings zeroed at command list reset), so a write through it lands at 0 + offset; hardware the
 * game was made for drops or ignores those, Mali faults. The counter says whether that happens.
 *
 *     %a  = OpConvertPtrToU %ulong %ptr
 *     %lo = OpULessThan %bool %a %limit
 *           OpSelectionMerge %m None
 *           OpBranchConditional %lo %hit %ok          (count: %lo %hit %m, the write after %m)
 *     %hit: %c = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %counter
 *           OpAtomicIAdd %uint %c Device|QueueFamily None %uint_1 ; OpBranch %m
 *     %ok:  the write ; OpBranch %m                    (guard only)
 *     %m:   [%r = OpPhi %T %r' %ok %null %hit]         (guard, an atomic with a result)
 *           the rest of the block
 * OpPhis elsewhere that named the split block as a parent name its last part. A write in a loop
 * header block (it holds an OpLoopMerge) is left as it is and counted as left. 64-bit integers are
 * needed: a module without the Int64 capability gets it only when add_int64 (the device has
 * shaderInt64; vkd3d-proton enables every feature the device has).
 */
#ifndef VKB_SPIRV_LOWVA_H
#define VKB_SPIRV_LOWVA_H

#include <stddef.h>
#include <stdint.h>

typedef struct vkb_lowva_stats {
    unsigned stores, atomics, copies; /* writes given the test */
    unsigned left;                    /* writes left untested (in loop headers) */
} vkb_lowva_stats;

/* The raw-address writes of a module (stores + atomics + copies to PhysicalStorageBuffer pointers); 0 when none
 * or not SPIR-V. A quick scan (no edit), for deciding whether a module needs a counter. */
unsigned vkb_spv_lowva_writes(const uint32_t *code, size_t size);

/* 1: rewritten (*out malloc'd, *out_size bytes), 0: nothing to do, -1: not possible (*why says why; the module is
 * left as it is). guard: skip the low writes, else only count them. */
int vkb_spv_lowva(const uint32_t *code, size_t size, uint64_t counter_va, uint64_t limit, int guard, int add_int64, uint32_t **out,
                  size_t *out_size, vkb_lowva_stats *st, const char **why);

#endif
