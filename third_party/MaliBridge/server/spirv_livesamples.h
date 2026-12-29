/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * live_samples (VKBRIDGE_SPV_LIVE_SAMPLES=1, a preset key): in a fragment shader, a texture picked by data (a NonUniform index into an
 * array of images) is read by live pixels only. The Mali-G925 r49p1 took a leftover register as the handle of such a texture (GPU read
 * faults at (low 24 bits of a float) x 32); a helper pixel, there only for its neighbours' gradients, can reach the read without having
 * run the code that made the index.
 *     %live  = !OpIsHelperInvocationEXT
 *     if (%live) %raw = the read, unchanged
 *     %r     = OpPhi %raw, 0
 * An implicit-level sample gets its gradients (OpDPdx / OpDPdy of its coordinate) just before it and becomes an explicit-gradient one.
 * Left as they are (*left): a sample with operands of its own or of an image with layers, one in a loop header block. A live pixel's value
 * changes only where the shader takes a derivative of a value it sampled this way (the helper's is 0).
 * Marked OpModuleProcessed "mb-live-samples". 1: rewritten (*out malloc'd), 0: nothing to do, -1: not possible (*why). */
#ifndef VKB_SPIRV_LIVESAMPLES_H
#define VKB_SPIRV_LIVESAMPLES_H

#include <stddef.h>
#include <stdint.h>

int vkb_spv_live_samples(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *sites, unsigned *left, const char **why);

#endif
