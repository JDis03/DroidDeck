/* SPDX-License-Identifier: GPL-3.0-or-later
 * Builds without SPIRV-Tools (VKB_HAVE_SPVTOOLS unset): the NMS encoder rewrite (nmsenc_xform.cpp) is not there, so the game keeps
 * its own modules (server_nmsenc.c logs the refusal once per encoder). */
#ifndef VKB_HAVE_SPVTOOLS
#include "nmsenc_xform.h"
#include <stdio.h>
int vkb_nmsenc_transform(const uint32_t *code, size_t bytes, uint32_t **out, size_t *out_bytes, char *err, size_t errn)
{
    (void)code, (void)bytes, (void)out, (void)out_bytes;
    if (err && errn) snprintf(err, errn, "this build has no SPIRV-Tools");
    return -1;
}
int vkb_nmsenc_freeze(const uint32_t *code, size_t bytes, uint32_t q, uint32_t **out, size_t *out_bytes, char *err, size_t errn)
{
    (void)code, (void)bytes, (void)q, (void)out, (void)out_bytes;
    if (err && errn) snprintf(err, errn, "this build has no SPIRV-Tools");
    return -1;
}
int vkb_nmsenc_fuse(const uint32_t *enc, size_t enc_bytes, const uint32_t *lib, size_t lib_bytes, unsigned out_words, uint32_t **out,
                    size_t *out_bytes, char *err, size_t errn)
{
    (void)enc, (void)enc_bytes, (void)lib, (void)lib_bytes, (void)out_words, (void)out, (void)out_bytes;
    if (err && errn) snprintf(err, errn, "this build has no SPIRV-Tools");
    return -1;
}
#endif
