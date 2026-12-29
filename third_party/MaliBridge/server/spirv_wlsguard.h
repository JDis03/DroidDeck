/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * wls_guard: Workgroup (shared) memory indices kept inside their variable (spirv_wlsguard.c).
 *
 * On Mali, Workgroup memory is plain GPU address space: an index past the end of a shared array
 * faults the GPU job (Silent Hill 2's h-0fe893eb reads s[0x400001FF] in lane 0 and selects the
 * value away; the X820's MediaTek driver hides the fault as a queue re-creation with the output
 * unwritten). Desktop GPUs give such an access an undefined value and go on.
 *
 * The pass (pad + clamp): every Workgroup array variable that a chain indexes at run time grows by
 * one element (N -> N + 1), and every such outer index becomes UMin(idx, N): an out-of-range load,
 * store or atomic lands in the pad element, an in-range one is unchanged bit for bit. Inner array
 * levels (arrays of arrays, arrays in structs) get UMin(idx, len - 1): no fault, and only an index
 * that was out of range already changes. Indices that are provably in range are left alone:
 * a constant below the length, a value made from LocalInvocationIndex / LocalInvocationId with a
 * constant workgroup size (id, id + c, id * c, id & c, id >> c, ...), and a loop counter whose
 * loop test (a constant bound) dominates the access.
 *
 * A variable used whole (an OpLoad / OpStore / OpCopyMemory of the array, a pointer to it passed
 * on) or with an initializer other than OpConstantNull / OpConstantComposite is not padded: its
 * loads get UMin(idx, N - 1), its stores and atomics stay as they are (counted unguarded). When
 * the padding would take the module's Workgroup memory past shared_limit, no variable is padded.
 * A 64-bit index is left (counted). The whole module is left (why) with
 * WorkgroupMemoryExplicitLayoutKHR, an OpPtrAccessChain into Workgroup memory, a Workgroup array
 * whose length is a specialization constant, or several entry points.
 *
 * Nothing else changes, and the output is a pure function of the input (new ids numbered from the
 * old bound, in order). VKB_WLS_AUDIT: the same analysis and counts, the module not changed.
 */
#ifndef VKB_SPIRV_WLSGUARD_H
#define VKB_SPIRV_WLSGUARD_H

#include <stddef.h>
#include <stdint.h>

enum { VKB_WLS_AUDIT = 1 };

typedef struct vkb_wlsguard_stats {
    unsigned total;                  /* access chains into Workgroup memory with at least one array-level index */
    unsigned bounded;                /* ... every index that needed it got a UMin */
    unsigned loads, stores, atomics; /* uses of the bounded chains */
    unsigned skipped;                /* ... every array-level index provably in range (no UMin) */
    unsigned skip_const, skip_proof; /* of skipped: by constant indices only / by an invocation-id or loop proof */
    unsigned unguarded;              /* ... an index left: 64-bit, or a store/atomic into a variable that is not padded */
    unsigned idx64;                  /* 64-bit indices left */
    unsigned umins;                  /* UMin instructions placed */
    unsigned vars, vars_padded;      /* Workgroup variables; padded */
    unsigned size_fallback;          /* 1: padding would pass shared_limit, nothing padded */
    unsigned wg_bytes;               /* the module's Workgroup bytes (before padding) */
    char padded[192];                /* "s[1024]->1025 t[64]->65" (cut with "..." when long) */
} vkb_wlsguard_stats;

/* 1: rewritten (*out malloc'd, *out_size bytes); 0: nothing to change, or VKB_WLS_AUDIT (nothing
 * allocated; st filled); -1: the module is left as it is (*why). shared_limit 0 = 32768. */
int vkb_spv_wls_guard(const uint32_t *code, size_t size, unsigned flags, unsigned shared_limit, uint32_t **out, size_t *out_size,
                      vkb_wlsguard_stats *st, const char **why);

/* The counts as the log line's text: "G of T Workgroup array accesses bounded (L loads, S stores, A atomics), K skipped ..." */
void vkb_wlsguard_line(const vkb_wlsguard_stats *st, char *buf, size_t n);

#endif
