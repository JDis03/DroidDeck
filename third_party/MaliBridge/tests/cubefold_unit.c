/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * cubefold_unit: the cube-map geometry shader fold (server/spirv_cubefold.c) on files: cubefold_unit <vs.spv> <gs.spv> [fs.spv]
 * [out.spv]. Prints "FOLD k=<faces> culled=<n> z=<0|1> bytes=<n>" or "REFUSED: <why>", and "FS ok|reads Layer/ViewIndex/PrimitiveId"
 * for a fragment shader; writes the folded vertex shader to out.spv when given (check it with spirv-val --target-env vulkan1.3).
 * Exit 0 when folded (and the fragment shader is fine), 1 otherwise.
 * Without arguments: the test shaders of cubefold_check (tests/shaders/cubefold/): the cube shadow and flat-face pairs fold with
 * the right face and cull counts, the back-face-cull and other-vertex shapes are refused; "OK: n of n" / "FAIL: ..." last.
 */
#include "spirv_cubefold.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t cube_vert[] = {
#include "cubefold_cube_vert.inc"
};
static const uint32_t cube_geom[] = {
#include "cubefold_cube_geom.inc"
};
static const uint32_t cube_frag[] = {
#include "cubefold_cube_frag.inc"
};
static const uint32_t flat_vert[] = {
#include "cubefold_flat_vert.inc"
};
static const uint32_t flat_geom[] = {
#include "cubefold_flat_geom.inc"
};
static const uint32_t badcull_geom[] = {
#include "cubefold_badcull_geom.inc"
};
static const uint32_t badmix_geom[] = {
#include "cubefold_badmix_geom.inc"
};
/* fixtures from Lies of P's D3D11 title on a Mali-G925 tablet (DXVK 3.2), the shapes the first device run refused */
static const uint32_t lop_e135_vert[] = {
#include "cubefold_lop_e135_vert.inc"
};
static const uint32_t lop_e135_geom[] = {
#include "cubefold_lop_e135_geom.inc"
};
static const uint32_t lop_layer_frag[] = {
#include "cubefold_lop_layer_frag.inc"
};

static int checks, fails;

static void expect(const char *name, const uint32_t *vs, size_t vn, const uint32_t *gs, size_t gn, int fold, uint32_t k, uint32_t culled, const char *why)
{
    vkb_cubefold_result r;
    size_t on = 0;
    uint32_t *out = vkb_cubefold_vs(vs, vn, gs, gn, 6, &on, &r);
    int ok = fold ? out && r.k == k && r.culled == culled : !out && strstr(r.why, why) != NULL;
    checks++;
    fails += !ok;
    if (out) printf("%s %s: folded, %u faces, %u culls dropped, z %d, %zu bytes\n", ok ? "PASS" : "FAIL", name, r.k, r.culled, r.uses_z, on);
    else printf("%s %s: refused: %s\n", ok ? "PASS" : "FAIL", name, r.why);
    free(out);
}

static int builtin(void)
{
    expect("cube shadow (UE4 shape)", cube_vert, sizeof(cube_vert), cube_geom, sizeof(cube_geom), 1, 6, 6, NULL);
    expect("flat face output", flat_vert, sizeof(flat_vert), flat_geom, sizeof(flat_geom), 1, 6, 0, NULL);
    expect("back-face cull", cube_vert, sizeof(cube_vert), badcull_geom, sizeof(badcull_geom), 0, 0, 0, "not a frustum cull");
    expect("outputs of another vertex", cube_vert, sizeof(cube_vert), badmix_geom, sizeof(badmix_geom), 0, 0, 0, "not vertex 0's function");
    expect("LoP e135 (gl_in Position as a loose input)", lop_e135_vert, sizeof(lop_e135_vert), lop_e135_geom, sizeof(lop_e135_geom), 1, 6, 0, NULL);
    {
        size_t on = 0;
        uint32_t *fl = vkb_cubefold_fs_layer(lop_layer_frag, sizeof(lop_layer_frag), &on);
        int ok = !vkb_cubefold_fs_ok(lop_layer_frag, sizeof(lop_layer_frag)) && fl && on;
        /* the rewrite reads ViewIndex, no Layer: a second rewrite finds nothing, the check sees ViewIndex */
        size_t on2 = 0;
        uint32_t *again = fl ? vkb_cubefold_fs_layer(fl, on, &on2) : NULL;
        ok = ok && !again && !vkb_cubefold_fs_ok(fl, on);
        if (fl && getenv("CUBEFOLD_UNIT_OUT")) {
            FILE *f = fopen(getenv("CUBEFOLD_UNIT_OUT"), "wb");
            if (f) fwrite(fl, 1, on, f), fclose(f);
        }
        checks++;
        fails += !ok;
        printf("%s LoP fragment shader reading Layer: rewritten to ViewIndex (%zu bytes)\n", ok ? "PASS" : "FAIL", on);
        free(fl);
        free(again);
    }
    checks++;
    int fs = vkb_cubefold_fs_ok(cube_frag, sizeof(cube_frag)) && !vkb_cubefold_fs_ok(cube_vert, sizeof(cube_vert));
    fails += !fs;
    printf("%s fragment shader check\n", fs ? "PASS" : "FAIL");
    checks++;
    int gsq = vkb_cubefold_is_gs(cube_geom, sizeof(cube_geom)) && !vkb_cubefold_is_gs(cube_vert, sizeof(cube_vert));
    fails += !gsq;
    printf("%s geometry model check\n", gsq ? "PASS" : "FAIL");
    if (fails) printf("FAIL: %d of %d checks failed\n", fails, checks);
    else printf("OK: %d of %d checks passed\n", checks, checks);
    return fails ? 1 : 0;
}

static uint32_t *slurp(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *b = malloc(n > 0 ? (size_t)n : 4);
    *size = b && fread(b, 1, (size_t)n, f) == (size_t)n ? (size_t)n : 0;
    fclose(f);
    return b;
}

int main(int argc, char **argv)
{
    if (argc == 1) return builtin();
    if (argc < 3) {
        fprintf(stderr, "usage: %s vs.spv gs.spv [fs.spv] [out.spv]\n", argv[0]);
        return 2;
    }
    size_t vn = 0, gn = 0, fn = 0, on = 0;
    uint32_t *vs = slurp(argv[1], &vn), *gs = slurp(argv[2], &gn);
    if (!vn || !gn) {
        fprintf(stderr, "cannot read the shaders\n");
        return 2;
    }
    int rc = 0;
    if (argc > 3 && strcmp(argv[3], "-")) {
        uint32_t *fs = slurp(argv[3], &fn);
        int ok = fn && vkb_cubefold_fs_ok(fs, fn);
        printf("FS %s\n", ok ? "ok" : "reads Layer/ViewIndex/PrimitiveId (or unreadable)");
        if (!ok) rc = 1;
        free(fs);
    }
    vkb_cubefold_result r;
    uint32_t *out = vkb_cubefold_vs(vs, vn, gs, gn, 6, &on, &r);
    if (!out) {
        printf("REFUSED: %s\n", r.why);
        return 1;
    }
    printf("FOLD k=%u culled=%u z=%d bytes=%zu\n", r.k, r.culled, r.uses_z, on);
    if (argc > 4) {
        FILE *f = fopen(argv[4], "wb");
        if (!f || fwrite(out, 1, on, f) != on) rc = 2;
        if (f) fclose(f);
    }
    free(out);
    free(vs);
    free(gs);
    return rc;
}
