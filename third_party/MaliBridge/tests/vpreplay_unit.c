/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * vpreplay_unit: server/spirv_vpreplay.c (GitHub #72's per-viewport replay, the module half) on its own.
 *   vpreplay_unit <out dir>
 * For each module below and K = 0..3: the variant is made, written to <out dir>/<name>_k<K>.spv (host/vpreplay_unit.sh runs
 * spirv-val over them), and read back: no BuiltIn ViewportIndex left in the stage, the ViewportIndex-only capabilities gone
 * (MultiViewport, ShaderViewportIndex, ShaderViewportIndexLayerEXT unless a Layer output stays), a pre-rasterization stage
 * with one OpINotEqual + OpSelect per OpReturn, a fragment stage with K as the variable's initializer, below SPIR-V 1.4 the
 * variable out of the entry point's interface (1.4 and later: kept), and the same output twice (a pure function).
 * Modules: tests/vpindex.vert (GLSL, SPIR-V 1.5, gl_Position in gl_PerVertex), tests/vpreplay_hlsl.vert.hlsl (HLSL as
 * DXVK/vkd3d-proton hand them: loose outputs, SPIR-V 1.0, SV_ViewportArrayIndex), tests/vpreplay_layer.vert (Layer written
 * too), tests/vpreplay_read.frag (a fragment shader reading gl_ViewportIndex). And the refusals: a geometry shader writing
 * it (-1), a vertex shader that writes none (0, nothing to do).
 * Prints "ok/FAIL <what>" per check and "OK: n checks" / "FAILED: f of n" last.
 */
#include "spirv_vpreplay.h"
#include "spirv_edit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t m_vert[] =
#include "vpindex_vert.inc"
;
static const uint32_t m_hlsl[] =
#include "vpreplay_hlsl_vert.inc"
;
static const uint32_t m_layer[] =
#include "vpreplay_layer_vert.inc"
;
static const uint32_t m_frag[] =
#include "vpreplay_read_frag.inc"
;
static const uint32_t m_gs[] =
#include "vpindex_gs_vi.inc"
;
static const uint32_t m_pt[] =
#include "vpindex_pt.inc"
;

static int checks, failed;
static void check(int ok, const char *fmt, const char *name, unsigned k)
{
    checks++;
    if (!ok) failed++;
    printf("%s ", ok ? "ok  " : "FAIL");
    printf(fmt, name, k);
    printf("\n");
}

static unsigned count_op(const spv_mod *m, uint16_t op)
{
    unsigned n = 0;
    for (uint32_t i = 0; i < m->count; i++) n += m->ins[i].op == op;
    return n;
}

static int has_vp_builtin(const spv_mod *m)
{
    for (uint32_t i = 0; i < m->count; i++) {
        const spv_inst *in = &m->ins[i];
        if (in->op == SpvOpDecorate && in->n >= 4 && in->w[1] == SpvDecorationBuiltIn && in->w[2] == 10) return 1;
    }
    return 0;
}

static void one(const char *dir, const char *name, const uint32_t *code, size_t size, uint32_t model, int layer_stays)
{
    vkb_vpr_info info;
    check(!vkb_spv_vpr_info(code, size, model, "main", &info, NULL) && info.viewport_index && !info.in_block, "%s: ViewportIndex seen%.0u",
          name, 0);
    check(vkb_spv_vpr_maybe(code, size), "%s: the quick look sees it%.0u", name, 0);
    spv_mod src;
    spv_parse(&src, code, size);
    unsigned returns = count_op(&src, SpvOpReturn), ne0 = count_op(&src, 171), sel0 = count_op(&src, 169);
    uint32_t version = spv_version(&src);
    spv_free(&src);
    for (unsigned k = 0; k < 4; k++) {
        uint32_t *out = NULL, *out2 = NULL;
        size_t n = 0, n2 = 0;
        const char *why = NULL;
        int r = vkb_spv_vpr_variant(code, size, model, "main", k, &out, &n, &why);
        check(r == 1, "%s: variant %u made", name, k);
        if (r != 1) {
            printf("     (%d: %s)\n", r, why ? why : "?");
            continue;
        }
        int r2 = vkb_spv_vpr_variant(code, size, model, "main", k, &out2, &n2, &why);
        check(r2 == 1 && n2 == n && !memcmp(out, out2, n), "%s: variant %u the same twice", name, k);
        char path[512];
        snprintf(path, sizeof(path), "%s/%s_k%u.spv", dir, name, k);
        FILE *f = fopen(path, "wb");
        check(f && fwrite(out, 1, n, f) == n, "%s: variant %u written", name, k);
        if (f) fclose(f);
        spv_mod m;
        int pr = spv_parse(&m, out, n);
        check(!pr, "%s: variant %u parses", name, k);
        check(!has_vp_builtin(&m), "%s: variant %u has no BuiltIn ViewportIndex", name, k);
        check(!spv_has_capability(&m, 57) && !spv_has_capability(&m, 70), "%s: variant %u has no MultiViewport / ShaderViewportIndex", name, k);
        check(spv_has_capability(&m, 5254) == layer_stays, "%s: variant %u has ShaderViewportIndexLayerEXT only with a Layer left", name, k);
        if (model != SpvExecutionModelFragment) {
            check(count_op(&m, 171) - ne0 == returns && count_op(&m, 169) - sel0 == returns, "%s: variant %u one compare + select per OpReturn", name, k);
        } else {
            /* the Private variable's initializer: an OpConstant of value K */
            int pinned = 0;
            for (uint32_t i = 0; i < m.count; i++) {
                const spv_inst *in = &m.ins[i];
                if (in->op != SpvOpVariable || in->n < 5 || in->w[2] != SpvStorageClassPrivate) continue;
                int d = spv_find_def(&m, in->w[3]);
                if (d >= 0 && m.ins[d].op == SpvOpConstant && m.ins[d].n >= 4 && m.ins[d].w[2] == k) pinned = 1;
            }
            check(pinned, "%s: variant %u reads K from a Private variable", name, k);
        }
        /* the interface: the variable listed from SPIR-V 1.4 on only */
        int listed_private = 0;
        for (uint32_t i = 0; i < m.count; i++)
            if (m.ins[i].op == SpvOpEntryPoint)
                for (uint32_t j = 3; j + 1 < m.ins[i].n; j++) {
                    int d = spv_find_def(&m, m.ins[i].w[j]);
                    if (d >= 0 && m.ins[d].op == SpvOpVariable && m.ins[d].w[2] == SpvStorageClassPrivate) listed_private = 1;
                }
        check(listed_private == (version >= 0x00010400u), "%s: variant %u interface as its SPIR-V version wants", name, k);
        spv_free(&m);
        free(out);
        free(out2);
    }
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    one(dir, "vpindex_vert", m_vert, sizeof(m_vert), SpvExecutionModelVertex, 0);
    one(dir, "hlsl_vert", m_hlsl, sizeof(m_hlsl), SpvExecutionModelVertex, 0);
    one(dir, "layer_vert", m_layer, sizeof(m_layer), SpvExecutionModelVertex, 1);
    one(dir, "read_frag", m_frag, sizeof(m_frag), SpvExecutionModelFragment, 0);
    uint32_t *out = NULL;
    size_t n = 0;
    const char *why = NULL;
    int r = vkb_spv_vpr_variant(m_gs, sizeof(m_gs), SpvExecutionModelGeometry, "main", 1, &out, &n, &why);
    check(r == -1, "%s: a geometry shader is refused%.0u", "vpindex_gs_vi", 0);
    free(out);
    out = NULL;
    r = vkb_spv_vpr_variant(m_pt, sizeof(m_pt), SpvExecutionModelVertex, "main", 1, &out, &n, &why);
    vkb_vpr_info info;
    check(r == 0 && !vkb_spv_vpr_info(m_pt, sizeof(m_pt), SpvExecutionModelVertex, "main", &info, NULL) && !info.viewport_index,
          "%s: a vertex shader without ViewportIndex: nothing to do%.0u", "vpindex_pt", 0);
    check(!vkb_spv_vpr_maybe(m_pt, sizeof(m_pt)), "%s: the quick look sees none%.0u", "vpindex_pt", 0);
    free(out);
    if (failed) {
        printf("FAILED: %d of %d\n", failed, checks);
        return 1;
    }
    printf("OK: %d checks\n", checks);
    return 0;
}
