/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A plain pass-through geometry shader, recognized so the pipeline can be built without it (spirv_gspass.c).
 */
#ifndef VKB_SPIRV_GSPASS_H
#define VKB_SPIRV_GSPASS_H

#include <stddef.h>
#include <stdint.h>

enum { VKB_GSPASS_POINTS = 1, VKB_GSPASS_LINES = 2, VKB_GSPASS_TRIANGLES = 3 };

/* 1 when the geometry shader `gs` only hands every vertex of its input primitive on, once and in order, with Position and
 * every varying copied unchanged to the same location, and the vertex shader `vs` produces each of those varyings at the
 * same location / component / type / interpolation; *kind is then the input kind (VKB_GSPASS_*): the pipeline's topology
 * must be a list of that kind (or, for lines, a strip). 0 otherwise (*why: the first reason, a static string; may be NULL). */
int vkb_gs_passthrough(const uint32_t *gs, size_t gs_size, const uint32_t *vs, size_t vs_size, int *kind, const char **why);
/* Set (server_children.c) once a pipeline-statistics query pool that counts geometry shader invocations / primitives exists: the stage is then kept. */
extern volatile int vkb_gspass_stats_pool;
#endif
