/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * spillremat: fewer values kept alive across a long shader. A value built only from read-only memory (loads from Input, PushConstant,
 * Uniform, UniformConstant variables or a StorageBuffer variable decorated NonWritable, through access chains), constants and pure
 * arithmetic (at most 6 levels deep) and used more than `span` instructions after it is made, in another block, is made again right
 * before that use (once per using block); the far use takes the new value. Re-evaluating the same operations on the same read-only
 * memory gives the same bits. Mali's compiler keeps such values in registers or spills them for the whole distance; made again they
 * cost a few loads instead (timed on the tablets' own compilers: Cyberpunk 2077's deferred-lighting fragment shaders -6..-18 %, The
 * Witcher 3's tiled-lighting compute shader -19 % on a Mali-G720 r44p1; on shaders that spill little it is SLOWER (+7..+16 %), so the
 * bridge runs it only on listed, device-timed modules).
 *
 * Ids are kept; new ids are taken from the module's bound up, in the order the copies are made, so the result is the same bytes every
 * time (the bridge compares it with the proven module's hash). Opcodes inside functions the pass does not know the operands of make it
 * give up (-1, *why) rather than guess.
 */
#ifndef VKB_SPIRV_SPILLREMAT_H
#define VKB_SPIRV_SPILLREMAT_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    unsigned values;  /* distinct values made again */
    unsigned uses;    /* far uses that now take a copy */
    unsigned points;  /* places copies were put */
    unsigned added;   /* instructions added */
} vkb_spillremat_stats;

/* 1: rewritten (*out malloc'd, *out_size bytes), 0: nothing to do, -1: not possible (*why). span: 800 for the listed modules. */
int vkb_spv_spillremat(const uint32_t *code, size_t size, unsigned span, uint32_t **out, size_t *out_size, vkb_spillremat_stats *st,
                       const char **why);

#endif
