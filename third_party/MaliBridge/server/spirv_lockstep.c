/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * lockstep: strided loops of a 32-thread compute shader given a workgroup-uniform trip count
 * (see spirv_lockstep.h).
 *
 * 1  one pass over the module: the GLCompute entry point and its local size, the
 *    LocalInvocationId variable and the values that are its x, 32-bit unsigned type and constants,
 *    Workgroup pointers, where each id is defined, the OpIAdds;
 * 2  each loop (OpLoopMerge) of the entry point's function, in layout order up to its merge
 *    block: the induction phi, the Workgroup accesses, the one way out and its test;
 * 3  the new code: a constant 0 (when the module has none), each new phi after the old one, its
 *    increment after the old one's, the exit test's operand changed.
 * Shape B (vkd3d-proton's dxil-spirv, RE Village c265/bb9c on a Mali-G925 tablet 11-22; RE2/RE3/DMC5's DXVK code is shape A): the loop
 * is a do-while whose continue block ends in OpBranchConditional c header merge, c = (i < n) computed in the header and also used
 * to guard the iteration's work (so it has two uses and can not be changed): a new test c' = (b < n) on the new phi goes right
 * before that branch and the branch takes c'. Accepted tests: i < n, n > i (unsigned or signed) to the header, i >= n, n <= i to
 * the merge; no other branch to the merge and no return inside; the branch after every Workgroup access.
 */
#include "spirv_lockstep.h"

#include <stdlib.h>
#include <string.h>

enum {
    OP_DECORATE = 71, OP_ENTRY_POINT = 15, OP_EXECUTION_MODE = 16, OP_EXECUTION_MODE_ID = 331, OP_TYPE_INT = 21,
    OP_TYPE_POINTER = 32, OP_CONSTANT = 43, OP_FUNCTION = 54, OP_CONSTANT_TRUE = 41, OP_CONSTANT_FALSE = 42, OP_CONSTANT_NULL = 46, OP_FUNCTION_END = 56, OP_VARIABLE = 59, OP_LOAD = 61,
    OP_STORE = 62, OP_COPY_MEMORY = 63, OP_COPY_MEMORY_SIZED = 64, OP_ACCESS_CHAIN = 65, OP_IN_BOUNDS_ACCESS_CHAIN = 66,
    OP_PTR_ACCESS_CHAIN = 67, OP_IN_BOUNDS_PTR_ACCESS_CHAIN = 70, OP_COMPOSITE_EXTRACT = 81, OP_COPY_OBJECT = 83, OP_IADD = 128,
    OP_UGREATER_THAN_EQUAL = 174, OP_ULESS_THAN_EQUAL = 178, OP_UGREATER_THAN = 172, OP_SGREATER_THAN = 173, OP_SGREATER_THAN_EQUAL = 175,
    OP_ULESS_THAN = 176, OP_SLESS_THAN = 177, OP_SLESS_THAN_EQUAL = 179, OP_ATOMIC_LOAD = 227, OP_ATOMIC_STORE = 228,
    OP_ATOMIC_FLAG_CLEAR = 319, OP_PHI = 245, OP_LOOP_MERGE = 246, OP_LABEL = 248, OP_BRANCH = 249,
    OP_BRANCH_CONDITIONAL = 250, OP_SWITCH = 251, OP_KILL = 252, OP_RETURN = 253, OP_RETURN_VALUE = 254, OP_UNREACHABLE = 255,
    OP_TERMINATE_INVOCATION = 4416,
};
enum { EXEC_GLCOMPUTE = 5, MODE_LOCAL_SIZE = 17, MODE_LOCAL_SIZE_ID = 38, BI_LOCAL_INVOCATION_ID = 27, SC_WORKGROUP = 4 };
enum { F_UINT_TYPE = 1, F_CONST = 2, F_LIID = 4, F_LIID_X_PTR = 8, F_LIID_VEC = 16, F_TID = 32, F_WG_TYPE = 64, F_WG = 128, F_LOCAL = 256, F_FALSE = 512, F_TRUE = 1024 };

#define MAX_BOUND (1u << 22)
#define MAX_LOOPS 32

typedef struct {
    uint16_t flags;
    uint32_t value; /* F_CONST */
    size_t def;     /* offset of the defining instruction (0: none / global) */
} idi;

typedef struct {
    size_t phi_at, add_at, cmp_operand; /* where the new phi and its increment go, the test's operand word */
    uint32_t pre_label, back_label;      /* the phi's incoming blocks: from before the loop, from the back edge */
    uint32_t phi_new, add_new;
    /* shape B: a new test before the continue block's branch (br_at), made like the old one with the phi replaced */
    size_t br_at;
    uint32_t cmp_op, cmp_type, cmp_a, cmp_b, cmp_new; /* cmp_a / cmp_b: 0 = the new phi */
} edit;

static int is_exit_op(uint32_t op);

/* shape B: the continue block's 'OpBranchConditional c header merge' (or 'c' merge header') on a test of the induction phi
 * against n from before the loop; 1 with the edit's test filled. ii/code as in vkb_spv_lockstep_loops. */
static int shape_b(const uint32_t *code, const idi *ii, uint32_t bound, size_t fstart, size_t fend, size_t label_at, size_t lend, uint32_t header,
                   uint32_t merge, uint32_t cont, uint32_t phi, size_t last_wg, edit *e)
{
    if (cont >= bound || !ii[cont].def || ii[cont].def <= label_at || ii[cont].def >= lend) return 0;
    size_t br = 0;
    for (size_t k = ii[cont].def; k < lend; k += code[k] >> 16) {
        uint32_t o = code[k] & 0xffff;
        if (k > ii[cont].def && o == OP_LABEL) return 0; /* the continue block must end in the branch */
        if (o == OP_BRANCH_CONDITIONAL) {
            br = k;
            break;
        }
        if (o == OP_BRANCH || o == OP_SWITCH || is_exit_op(o)) return 0;
    }
    if (!br || (code[br] >> 16) < 4 || br < last_wg) return 0;
    const uint32_t *b = code + br + 1;
    int to_header = b[1] == header && b[2] == merge, to_merge = b[1] == merge && b[2] == header;
    if (!to_header && !to_merge) return 0;
    /* nothing else leaves the loop */
    for (size_t k = label_at; k < lend; k += code[k] >> 16) {
        uint32_t o = code[k] & 0xffff, l = code[k] >> 16;
        const uint32_t *p = code + k + 1;
        if (is_exit_op(o)) return 0;
        if (k == br) continue;
        if (o == OP_BRANCH && p[0] == merge) return 0;
        if (o == OP_BRANCH_CONDITIONAL && l >= 4 && (p[1] == merge || p[2] == merge)) return 0;
        if (o == OP_SWITCH)
            for (uint32_t q = 1; q < l - 1; q += 2)
                if (p[q] == merge) return 0;
    }
    uint32_t c = b[0];
    if (c >= bound || !ii[c].def || (code[ii[c].def] >> 16) != 5) return 0;
    const uint32_t *cw = code + ii[c].def + 1;
    uint32_t co = code[ii[c].def] & 0xffff, nv = 0;
    int i_first = cw[2] == phi, i_second = cw[3] == phi;
    if (i_first == i_second) return 0;
    /* continue while i < n: (i < n) or (n > i) to the header; (i >= n) or (n <= i) to the merge */
    int ok = to_header ? ((i_first && (co == OP_ULESS_THAN || co == OP_SLESS_THAN)) || (i_second && (co == OP_UGREATER_THAN || co == OP_SGREATER_THAN)))
                       : ((i_first && (co == OP_UGREATER_THAN_EQUAL || co == OP_SGREATER_THAN_EQUAL)) ||
                          (i_second && (co == OP_ULESS_THAN_EQUAL || co == OP_SLESS_THAN_EQUAL)));
    if (!ok) return 0;
    nv = i_first ? cw[3] : cw[2];
    if (nv >= bound || !((ii[nv].flags & F_CONST) || (ii[nv].def && ii[nv].def < label_at))) return 0;
    (void)fstart, (void)fend;
    e->br_at = br, e->cmp_op = co, e->cmp_type = cw[0], e->cmp_a = i_first ? 0 : nv, e->cmp_b = i_first ? nv : 0;
    return 1;
}

static int wg_access(const idi *ii, uint32_t bound, uint32_t op, const uint32_t *w, uint32_t len)
{
#define WG(k) ((k) < len - 1 && w[k] < bound && (ii[w[k]].flags & F_WG))
    switch (op) {
    case OP_LOAD:
    case OP_ATOMIC_LOAD:
        return WG(2);
    case OP_STORE:
    case OP_ATOMIC_STORE:
    case OP_ATOMIC_FLAG_CLEAR:
        return WG(0);
    case OP_COPY_MEMORY:
    case OP_COPY_MEMORY_SIZED:
        return WG(0) || WG(1);
    default:
        return op >= 229 && op <= 242 ? WG(2) : (op == 318 || op == 5614 || op == 5615 || op == 6035) ? WG(2) : 0;
    }
#undef WG
}

static int is_exit_op(uint32_t op)
{
    return op == OP_RETURN || op == OP_RETURN_VALUE || op == OP_KILL || op == OP_UNREACHABLE || op == OP_TERMINATE_INVOCATION;
}

static __thread unsigned last_shape_b;
unsigned vkb_spv_lockstep_last_shape_b(void) { return last_shape_b; }

/* The proof that the extra iterations the rewrite gives an invocation do nothing (auto mode only).
 *
 * Invocation t (0 <= t < W) has i = t + W*k in iteration k and leaves after its own last iteration k_t, the first with i >= n. In
 * every later iteration k > k_t EVERY invocation u has i = u + W*k >= W*(k_t+1) > t + W*k_t >= n: the whole group is past the end.
 * Those are the only iterations the rewrite adds, so what has to be shown is that an iteration in which every invocation is past
 * the end changes nothing the rest of the shader (or a later iteration, or the code after the loop) can see.
 *
 * Facts about values in such an iteration (K_F: a bool that is false, K_T: true, K_Z: a uint that is 0), from i < n, n > i, n <= i,
 * constants, logic and arithmetic on those, phis whose incoming edges are dead or hold such values, and loads of shared memory that
 * every iteration zeroes first (below). Blocks never entered in such an iteration: every incoming edge is a dead one (fixpoint).
 * Then, in the blocks that are entered:
 *  - no calls, no inner loops, no image writes or texel pointers, and stores / atomics only to
 *      a Function or Private variable;
 *      an atomic add/sub/or/xor/umax of a value that is 0 (changes nothing);
 *      a constant stored (every iteration, by every invocation: selection depth 0) to a fixed address or the invocation's own slot
 *      (indices constants or the local id), when the variable is not used after the loop and every read of it in the loop is of
 *      such an address too (the read sees what the iteration's own store put there, as in the loop's own iterations);
 *      anything else to a "scratch" shared variable: not used after the loop, and its reads in the loop have results that only dead
 *      blocks use (a ballot word read only by code that is not entered when nobody is in range).
 *  - a load of shared memory is a K_Z fact when every write to its variable in the loop (outside dead blocks) stores a K_Z value or
 *    is an atomic of one, and a store of 0 to the same address comes earlier in the loop at depth 0.
 *  - a loop-carried phi (other than i) may change, but every value the loop defines and the code after it uses must either equal
 *    such a phi that keeps its value in these iterations (new = old + a K_Z value, ...), or be used only in blocks entered by
 *    invocation 0 alone, whose own trip count the rewrite leaves as it is (its b equals its i). */
enum { K_F = 1, K_T = 2, K_Z = 4, K_L = 8 };
enum { OP_FUNCTION_CALL = 57, OP_IMAGE_TEXEL_POINTER = 60, OP_IMAGE_WRITE = 99, OP_SELECT = 169, OP_IEQUAL = 170, OP_INOTEQUAL = 171,
       OP_LOGICAL_OR = 166, OP_LOGICAL_AND = 167, OP_LOGICAL_NOT = 168,
       OP_IMUL = 132, OP_ISUB = 130, OP_BIT_OR = 197, OP_BIT_XOR = 198, OP_BIT_AND = 199, OP_SHR_L = 194, OP_SHR_A = 195, OP_SHL = 196,
       OP_BITCAST = 124, OP_UCONVERT = 113, OP_SELECTION_MERGE = 247, OP_ATOMIC_EXCHANGE = 229, OP_ATOMIC_XOR = 242,
       OP_BIT_COUNT = 205, OP_BIT_FIELD_UEXTRACT = 202 };

typedef struct {
    size_t at;
    uint32_t ptr;
} init_store;

typedef struct {
    uint8_t *k, *dead, *l0, *bad;
    uint16_t *pc, *pd;
    const uint32_t *code;
    const idi *ii;
    uint32_t bound;
    init_store init[64];
    unsigned ninit;
    size_t hdr, lend, fend, merge_at;
    uint32_t hdr_label, cont;
} prf;

static int pz(const prf *p, uint32_t x)
{
    return x < p->bound && ((p->k[x] & K_Z) || ((p->ii[x].flags & F_CONST) && p->ii[x].value == 0));
}
static int pk(const prf *p, uint32_t x, int f)
{
    if (x >= p->bound) return 0;
    if (p->ii[x].flags & F_FALSE) return f == K_F;
    if (p->ii[x].flags & F_TRUE) return f == K_T;
    return (p->k[x] & f) != 0;
}
static int is_c0(const prf *p, uint32_t x) { return x < p->bound && (p->ii[x].flags & F_CONST) && p->ii[x].value == 0; }

/* v holds the same value as header phi q in an iteration with the whole group past the end */
static int same_as(const prf *p, uint32_t v, uint32_t q, int depth)
{
    if (v == q) return 1;
    if (depth > 8 || v >= p->bound || !p->ii[v].def) return 0;
    const uint32_t *w = p->code + p->ii[v].def;
    uint32_t op = w[0] & 0xffff, len = w[0] >> 16;
    w++;
    switch (op) {
    case OP_PHI:
        for (uint32_t k = 2; k + 1 <= len - 2; k += 2)
            if (!(w[k + 1] < p->bound && p->dead[w[k + 1]]) && !same_as(p, w[k], q, depth + 1)) return 0;
        return len >= 5;
    case OP_IADD:
    case OP_BIT_OR:
    case OP_BIT_XOR:
        return len == 5 && ((same_as(p, w[2], q, depth + 1) && pz(p, w[3])) || (same_as(p, w[3], q, depth + 1) && pz(p, w[2])));
    case OP_ISUB:
        return len == 5 && same_as(p, w[2], q, depth + 1) && pz(p, w[3]);
    case OP_SELECT:
        if (len != 6) return 0;
        if (pk(p, w[2], K_F)) return same_as(p, w[4], q, depth + 1);
        if (pk(p, w[2], K_T)) return same_as(p, w[3], q, depth + 1);
        return same_as(p, w[3], q, depth + 1) && same_as(p, w[4], q, depth + 1);
    default:
        return 0;
    }
}

/* the variable a Workgroup pointer points into (0: not one) */
static uint32_t wg_base(const prf *p, uint32_t ptr)
{
    for (int d = 0; d < 8 && ptr < p->bound; d++) {
        size_t def = p->ii[ptr].def;
        if (!def) return (p->ii[ptr].flags & F_WG) ? ptr : 0;
        uint32_t op = p->code[def] & 0xffff;
        if (op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN) ptr = p->code[def + 3];
        else return 0;
    }
    return 0;
}

static int same_addr(const prf *p, uint32_t a, uint32_t b)
{
    if (a == b) return 1;
    if (a >= p->bound || b >= p->bound || !p->ii[a].def || !p->ii[b].def) return 0;
    const uint32_t *x = p->code + p->ii[a].def, *y = p->code + p->ii[b].def;
    if (x[0] != y[0] || (x[0] & 0xffff) != OP_ACCESS_CHAIN) return 0;
    for (uint32_t q = 3; q < (x[0] >> 16); q++)
        if (x[q] != y[q]) return 0;
    return 1;
}

/* a fixed address, or (own) the invocation's own slot: a variable, or access chains on one with indices that are constants (and, for
 * own, the local id x) */
static int addr_kind(const prf *p, uint32_t ptr, int own)
{
    for (int d = 0; d < 6 && ptr < p->bound; d++) {
        size_t def = p->ii[ptr].def;
        if (!def) return 1;
        uint32_t op = p->code[def] & 0xffff, len = p->code[def] >> 16;
        if (op != OP_ACCESS_CHAIN && op != OP_IN_BOUNDS_ACCESS_CHAIN) return 0;
        for (uint32_t q = 4; q < len; q++) {
            uint32_t x = p->code[def + q];
            if (x >= p->bound || !((p->ii[x].flags & F_CONST) || (own && (p->ii[x].flags & F_TID)))) return 0;
        }
        ptr = p->code[def + 3];
    }
    return 0;
}

/* a load of shared memory that reads 0: its variable only ever gets zero (or nothing) in these iterations, and the address was
 * zeroed earlier in the iteration */
static int zload(const prf *p, uint32_t ptr, size_t at)
{
    uint32_t v = wg_base(p, ptr);
    if (!v || p->bad[v]) return 0;
    for (unsigned s = 0; s < p->ninit; s++)
        if (p->init[s].at < at && same_addr(p, p->init[s].ptr, ptr)) return 1;
    return 0;
}

static void facts(prf *p, uint32_t phi, uint32_t nv)
{
    const uint32_t *code = p->code;
    for (size_t k = p->hdr; k < p->fend; k += code[k] >> 16) {
        uint32_t op = code[k] & 0xffff, len = code[k] >> 16;
        const uint32_t *w = code + k + 1;
        if (len < 4 || w[1] >= p->bound) continue;
        uint32_t r = w[1], a = w[2], b = len > 4 ? w[3] : 0, f = 0;
        switch (op) {
        case OP_ULESS_THAN:
            if (a == phi && b == nv) f = K_F;
            break;
        case OP_UGREATER_THAN:
            if (a == nv && b == phi) f = K_F;
            else if (pz(p, a) && is_c0(p, b)) f = K_F;
            break;
        case OP_ULESS_THAN_EQUAL:
            if (a == nv && b == phi) f = K_T;
            break;
        case OP_UGREATER_THAN_EQUAL:
            if (a == phi && b == nv) f = K_T;
            break;
        case OP_INOTEQUAL:
            if ((pz(p, a) && is_c0(p, b)) || (pz(p, b) && is_c0(p, a))) f = K_F;
            break;
        case OP_IEQUAL:
            if (a < p->bound && b < p->bound && (((p->ii[a].flags & F_TID) && is_c0(p, b)) || ((p->ii[b].flags & F_TID) && is_c0(p, a)))) {
                f = K_L;
                break;
            }
            if ((pz(p, a) && is_c0(p, b)) || (pz(p, b) && is_c0(p, a))) f = K_T;
            break;
        case OP_LOGICAL_NOT:
            f = pk(p, a, K_F) ? K_T : pk(p, a, K_T) ? K_F : 0;
            break;
        case OP_LOGICAL_AND:
            f = (pk(p, a, K_F) || pk(p, b, K_F)) ? K_F : (pk(p, a, K_T) && pk(p, b, K_T)) ? K_T : 0;
            if (pk(p, a, K_L) || pk(p, b, K_L)) f |= K_L;
            break;
        case OP_LOGICAL_OR:
            f = (pk(p, a, K_F) && pk(p, b, K_F)) ? K_F : (pk(p, a, K_T) || pk(p, b, K_T)) ? K_T : 0;
            break;
        case OP_SELECT:
            if (len == 6 && ((pk(p, a, K_F) && pz(p, w[4])) || (pk(p, a, K_T) && pz(p, b)) || (pz(p, b) && pz(p, w[4])))) f = K_Z;
            break;
        case OP_PHI: {
            int z = len >= 5, fa = len >= 5, ta = len >= 5;
            for (uint32_t q = 2; q + 1 <= len - 2; q += 2) {
                if (w[q + 1] < p->bound && p->dead[w[q + 1]]) continue;
                if (!pz(p, w[q])) z = 0;
                if (!pk(p, w[q], K_F)) fa = 0;
                if (!pk(p, w[q], K_T)) ta = 0;
            }
            f = (z ? K_Z : 0) | (fa ? K_F : 0) | (ta ? K_T : 0);
            break;
        }
        case OP_LOAD:
        case OP_ATOMIC_LOAD:
            if (zload(p, a, k)) f = K_Z;
            break;
        case OP_BIT_AND:
        case OP_IMUL:
            if (pz(p, a) || pz(p, b)) f = K_Z;
            break;
        case OP_IADD:
        case OP_BIT_OR:
        case OP_BIT_XOR:
        case OP_ISUB:
            if (pz(p, a) && pz(p, b)) f = K_Z;
            break;
        case OP_SHL:
        case OP_SHR_L:
        case OP_SHR_A:
        case OP_COPY_OBJECT:
        case OP_BITCAST:
        case OP_UCONVERT:
        case OP_BIT_COUNT:
        case OP_BIT_FIELD_UEXTRACT:
            if (pz(p, a)) f = K_Z;
            break;
        default:
            break;
        }
        p->k[r] |= (uint8_t)f;
    }
}

static void dead_blocks(prf *p, size_t hdr, size_t lend, uint32_t hdr_label, int lane0)
{
    uint8_t *dead = lane0 ? p->l0 : p->dead;
    const uint32_t *code = p->code;
    memset(p->pc, 0, p->bound * sizeof(uint16_t));
    memset(p->pd, 0, p->bound * sizeof(uint16_t));
    uint32_t cur = 0;
    for (size_t k = hdr; k < lend; k += code[k] >> 16) {
        uint32_t op = code[k] & 0xffff, len = code[k] >> 16;
        const uint32_t *w = code + k + 1;
        if (op == OP_LABEL) cur = w[0];
        int cd = cur < p->bound && dead[cur];
        if (op == OP_BRANCH && w[0] < p->bound) {
            p->pc[w[0]]++;
            if (cd) p->pd[w[0]]++;
        } else if (op == OP_BRANCH_CONDITIONAL && len >= 4 && w[1] < p->bound && w[2] < p->bound) {
            p->pc[w[1]]++, p->pc[w[2]]++;
            if (cd || pk(p, w[0], lane0 ? K_L : K_F)) p->pd[w[1]]++;
            if (cd || (!lane0 && pk(p, w[0], K_T))) p->pd[w[2]]++;
        } else if (op == OP_SWITCH) {
            if (len >= 3 && w[1] < p->bound) p->pc[w[1]]++, p->pd[w[1]] += cd;
            for (uint32_t q = 3; q <= len - 2; q += 2)
                if (w[q] < p->bound) p->pc[w[q]]++, p->pd[w[q]] += cd;
        }
    }
    for (size_t k = hdr; k < lend; k += code[k] >> 16)
        if ((code[k] & 0xffff) == OP_LABEL && code[k + 1] != hdr_label && code[k + 1] < p->bound)
            dead[code[k + 1]] = p->pc[code[k + 1]] > 0 && p->pc[code[k + 1]] == p->pd[code[k + 1]];
}

/* the variable v is used after the loop */
static int used_after(const prf *p, uint32_t v)
{
    for (size_t k = p->lend; k < p->fend; k += p->code[k] >> 16)
        for (uint32_t q = 1; q < (p->code[k] >> 16); q++) {
            uint32_t x = p->code[k + q];
            if (x == v) return 1;
            /* a pointer into it made anywhere (before the loop too), or a shared pointer of unknown origin */
            if (x && x < p->bound && (p->ii[x].flags & F_WG)) {
                uint32_t b = wg_base(p, x);
                if (!b || b == v) return 1;
            }
        }
    return 0;
}

/* the value r is used outside the dead blocks of the loop, or after it */
static int used_live(const prf *p, uint32_t r, size_t def_at)
{
    uint32_t cur = 0;
    for (size_t k = p->hdr; k < p->fend; k += p->code[k] >> 16) {
        uint32_t len = p->code[k] >> 16;
        if (k < p->lend && (p->code[k] & 0xffff) == OP_LABEL) cur = p->code[k + 1];
        if (k == def_at || (k < p->lend && cur < p->bound && p->dead[cur])) continue;
        for (uint32_t q = 1; q < len; q++)
            if (p->code[k + q] == r) return 1;
    }
    return 0;
}

enum { W_COLLECT = 0, W_VERIFY = 1 };
static int atomic_noop(const prf *p, uint32_t op, const uint32_t *w, uint32_t len)
{
    return (op == 234 || op == 235 || op == 239 || op == 241 || op == 242) && len >= 7 && pz(p, w[5]);
}

/* the shared variable v is only read, in the loop, at fixed / own addresses */
static int reads_local(const prf *p, uint32_t v)
{
    uint32_t cur = 0;
    for (size_t k = p->hdr; k < p->lend; k += p->code[k] >> 16) {
        uint32_t op = p->code[k] & 0xffff, len = p->code[k] >> 16;
        const uint32_t *w = p->code + k + 1;
        if (op == OP_LABEL) cur = w[0];
        if (cur < p->bound && p->dead[cur]) continue;
        int rd = (op == OP_LOAD || op == OP_ATOMIC_LOAD || (op >= OP_ATOMIC_EXCHANGE && op <= OP_ATOMIC_XOR)) && len >= 4;
        if (rd && wg_base(p, w[2]) == v && !addr_kind(p, w[2], 1)) return 0;
        if ((op == OP_COPY_MEMORY || op == OP_COPY_MEMORY_SIZED) && len >= 3 && wg_base(p, w[1]) == v) return 0;
    }
    return 1;
}

/* the shared variable v has no reads in the loop whose results are used outside dead blocks */
static int scratch(const prf *p, uint32_t v)
{
    uint32_t cur = 0;
    if (used_after(p, v)) return 0;
    for (size_t k = p->hdr; k < p->lend; k += p->code[k] >> 16) {
        uint32_t op = p->code[k] & 0xffff, len = p->code[k] >> 16;
        const uint32_t *w = p->code + k + 1;
        if (op == OP_LABEL) cur = w[0];
        if (cur < p->bound && p->dead[cur]) continue;
        int rd = (op == OP_LOAD || op == OP_ATOMIC_LOAD || (op >= OP_ATOMIC_EXCHANGE && op <= OP_ATOMIC_XOR)) && len >= 4;
        if (rd && wg_base(p, w[2]) == v && used_live(p, w[1], k)) return 0;
        if ((op == OP_COPY_MEMORY || op == OP_COPY_MEMORY_SIZED) && len >= 3 && wg_base(p, w[1]) == v) return 0;
    }
    return 1;
}

/* one walk over the blocks of the loop that are entered: W_COLLECT notes the depth-0 stores of 0 and the shared variables that get
 * anything else; W_VERIFY decides if the loop's effects are all allowed. Returns 0 on a refusal. */
static int walk(prf *p, int phase)
{
    const uint32_t *code = p->code;
    const idi *ii = p->ii;
    uint32_t bound = p->bound, cur = 0;
    unsigned depth = 0, stack[64];
    int ok = 1;
    if (phase == W_COLLECT) memset(p->bad, 0, bound), p->ninit = 0;
    for (size_t k = p->hdr; ok && k < p->lend; k += code[k] >> 16) {
        uint32_t op = code[k] & 0xffff, len = code[k] >> 16;
        const uint32_t *w = code + k + 1;
        if (op == OP_LABEL) {
            cur = w[0];
            while (depth && stack[depth - 1] == cur) depth--;
        }
        if (op == OP_SELECTION_MERGE && depth < 64) stack[depth++] = w[0];
        if (phase == W_VERIFY) {
            /* a branch to the continue target from inside a construct, or a conditional one, lets an invocation skip blocks "every
             * invocation runs every iteration" (depth 0) counts on */
            if (op == OP_BRANCH_CONDITIONAL && len >= 4 && (w[1] == p->cont || w[2] == p->cont)) ok = 0;
            if (op == OP_BRANCH && w[0] == p->cont && depth > 0) ok = 0;
            if (op == OP_SWITCH && len >= 3) {
                if (w[1] == p->cont) ok = 0;
                for (uint32_t q = 3; q <= len - 2; q += 2)
                    if (w[q] == p->cont) ok = 0;
            }
        }
        if (cur < bound && p->dead[cur]) continue;
        if (phase == W_VERIFY) {
            if (op == OP_LOOP_MERGE && k != p->merge_at) ok = 0;
            if (op == OP_FUNCTION_CALL || op == OP_IMAGE_WRITE || op == OP_IMAGE_TEXEL_POINTER) ok = 0;
            if (op == OP_ATOMIC_FLAG_CLEAR || op == 318 || op == 5614 || op == 5615 || op == 6035) ok = 0;
        }
        if (op == OP_STORE || op == OP_ATOMIC_STORE) {
            uint32_t ptr = w[0], val = op == OP_STORE ? w[1] : w[3];
            if (ptr >= bound) {
                ok = 0;
                break;
            }
            if (ii[ptr].flags & F_LOCAL) {
                /* a Function / Private variable written in an iteration that is entered: what it holds after the loop would differ */
                if (phase == W_VERIFY) ok = 0;
                continue;
            }
            uint32_t v = wg_base(p, ptr);
            if (phase == W_COLLECT) {
                if (!v) continue;
                if (pz(p, val)) {
                    if (depth == 0 && p->ninit < 64) p->init[p->ninit++] = (init_store){k, ptr};
                } else p->bad[v] = 1;
            } else {
                int konst = val < bound && ((ii[val].flags & F_CONST) || pz(p, val));
                if (!v) ok = 0;
                else if (konst && depth == 0 && addr_kind(p, ptr, 1) && !used_after(p, v) && reads_local(p, v)) ;
                else if (scratch(p, v)) ;
                else ok = 0;
            }
        } else if (op >= OP_ATOMIC_EXCHANGE && op <= OP_ATOMIC_XOR && len >= 6) {
            uint32_t ptr = w[2];
            if (ptr < bound && (ii[ptr].flags & F_LOCAL)) {
                if (phase == W_VERIFY) ok = 0;
                continue;
            }
            uint32_t v = wg_base(p, ptr);
            if (atomic_noop(p, op, w, len)) continue;
            if (phase == W_COLLECT) {
                if (v) p->bad[v] = 1;
            } else if (!v || !scratch(p, v)) ok = 0;
        } else if (op == OP_COPY_MEMORY || op == OP_COPY_MEMORY_SIZED) {
            if (phase == W_COLLECT) {
                if (w[0] < bound && wg_base(p, w[0])) p->bad[wg_base(p, w[0])] = 1;
            } else ok = 0; /* a copy into any memory in an iteration that is entered */
        }
    }
    return ok;
}

static int past_end_inert(const uint32_t *code, const idi *ii, uint32_t bound, size_t fend, size_t hdr, size_t lend, uint32_t phi,
                          uint32_t addres, uint32_t nv, size_t loop_merge_at)
{
    /* subgroup / group operations count invocations: the ones that would have left now count; calls may touch shared memory unseen */
    for (size_t k = hdr; k < fend; k += code[k] >> 16) {
        uint32_t op = code[k] & 0xffff;
        if ((op >= 261 && op <= 271) || (op >= 333 && op <= 366) || (op >= 4421 && op <= 4432) || (op >= 5000 && op <= 5020) || op == 5296 ||
            (k >= lend && op == OP_FUNCTION_CALL))
            return 0;
    }
    prf p = {0};
    p.k = calloc(bound, 1), p.dead = calloc(bound, 1), p.l0 = calloc(bound, 1), p.bad = calloc(bound, 1);
    p.pc = calloc(bound, 2), p.pd = calloc(bound, 2);
    p.code = code, p.ii = ii, p.bound = bound, p.hdr = hdr, p.lend = lend, p.fend = fend, p.merge_at = loop_merge_at, p.cont = code[loop_merge_at + 2];
    int ok = p.k && p.dead && p.l0 && p.bad && p.pc && p.pd;
    p.hdr_label = ok ? code[hdr + 1] : 0;
    uint32_t hdr_label = p.hdr_label;
    for (int pass = 0; ok && pass < 8; pass++) {
        walk(&p, W_COLLECT);
        facts(&p, phi, nv);
        dead_blocks(&p, hdr, lend, hdr_label, 0);
        dead_blocks(&p, lend, fend, 0, 1);
    }
    if (ok) ok = walk(&p, W_VERIFY);
    /* a loop-carried phi that keeps its value is as good as a value from before the loop; every other value of the loop may only be used
     * after it by code that runs for invocation 0 alone */
    uint8_t *same = ok ? calloc(bound, 1) : NULL;
    if (ok && !same) ok = 0;
    for (size_t k = hdr + (code[hdr] >> 16); ok && k < loop_merge_at; k += code[k] >> 16) {
        uint32_t op = code[k] & 0xffff, len = code[k] >> 16;
        const uint32_t *w = code + k + 1;
        if (op != OP_PHI || w[1] == phi || len < 5 || w[1] >= bound) continue;
        int keeps = 1;
        for (uint32_t q = 2; q + 1 <= len - 2; q += 2)
            if (w[q + 1] < bound && w[q + 1] != hdr_label && ii[w[q + 1]].def > hdr && !same_as(&p, w[q], w[1], 0)) keeps = 0;
        same[w[1]] = (uint8_t)keeps;
    }
    uint32_t cur = 0;
    for (size_t k = lend; ok && k < fend; k += code[k] >> 16) {
        uint32_t len = code[k] >> 16;
        if ((code[k] & 0xffff) == OP_LABEL) cur = code[k + 1];
        for (uint32_t q = 1; ok && q < len; q++) {
            uint32_t x = code[k + q];
            if (!x || x >= bound || !ii[x].def || ii[x].def < hdr || ii[x].def >= lend) continue;
            uint32_t dop = code[ii[x].def] & 0xffff;
            /* the defs table also holds, for an id first seen as an operand of an instruction without a result, that instruction */
            if (dop == OP_LABEL || same[x] || (ii[x].flags & F_CONST) || dop == OP_STORE || dop == OP_COPY_MEMORY ||
                dop == OP_COPY_MEMORY_SIZED || dop == OP_ATOMIC_STORE || dop == OP_IMAGE_WRITE || code[ii[x].def + 2] != x)
                continue;
            int inv = 0;
            for (size_t h = hdr + (code[hdr] >> 16); !inv && h < loop_merge_at; h += code[h] >> 16) {
                const uint32_t *hw = code + h + 1;
                if ((code[h] & 0xffff) == OP_PHI && hw[1] != phi && hw[1] < bound && same[hw[1]] && same_as(&p, x, hw[1], 0)) inv = 1;
            }
            if (inv) continue;
            if (!(cur < bound && p.l0[cur])) ok = 0;
        }
    }
    (void)addres;
    free(same), free(p.k), free(p.dead), free(p.l0), free(p.bad), free(p.pc), free(p.pd);
    return ok;
}

static int lockstep_core(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *loops, unsigned *rejected,
                         const char **why, int proof, unsigned subgroup, uint32_t *bphis)
{
    *out = NULL, *out_size = 0, *loops = 0, *why = NULL;
    last_shape_b = 0;
    size_t n = size / 4;
    if (n < 5 || (size & 3) || code[0] != 0x07230203u) return 0;
    uint32_t bound = code[3];
    if (!bound || bound > MAX_BOUND) {
        *why = "id bound out of range";
        return -1;
    }
    idi *ii = calloc(bound, sizeof(*ii));
    if (!ii) {
        *why = "out of memory";
        return -1;
    }
    int rc = 0;
    uint32_t entry = 0, ls[3] = {0, 0, 0}, ls_id[3] = {0, 0, 0}, uint_t = 0, zero = 0;
    int nentries = 0;
    size_t first_fn = 0;
    edit ed[MAX_LOOPS];
    unsigned ne = 0;

    /* 1 */
    for (size_t i = 5; i < n;) {
        uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
        if (!len || i + len > n) {
            *why = "malformed instruction stream";
            rc = -1;
            goto out;
        }
        const uint32_t *w = code + i + 1;
        uint32_t nw = len - 1;
        switch (op) {
        case OP_ENTRY_POINT:
            if (nw >= 2 && w[0] == EXEC_GLCOMPUTE) entry = w[1], nentries++;
            break;
        case OP_EXECUTION_MODE:
            if (nw >= 5 && w[1] == MODE_LOCAL_SIZE) ls[0] = w[2], ls[1] = w[3], ls[2] = w[4];
            break;
        case OP_EXECUTION_MODE_ID:
            if (nw >= 5 && w[1] == MODE_LOCAL_SIZE_ID) ls_id[0] = w[2], ls_id[1] = w[3], ls_id[2] = w[4];
            break;
        case OP_DECORATE:
            if (nw >= 3 && w[1] == 11 && w[2] == BI_LOCAL_INVOCATION_ID && w[0] < bound) ii[w[0]].flags |= F_LIID;
            break;
        case OP_TYPE_INT:
            if (nw >= 3 && w[1] == 32 && w[2] == 0 && w[0] < bound) {
                ii[w[0]].flags |= F_UINT_TYPE;
                if (!uint_t) uint_t = w[0];
            }
            break;
        case OP_TYPE_POINTER:
            if (nw >= 3 && w[1] == SC_WORKGROUP && w[0] < bound) ii[w[0]].flags |= F_WG_TYPE;
            break;
        case OP_CONSTANT:
            if (!first_fn && nw == 3 && w[0] < bound && w[1] < bound && (ii[w[0]].flags & F_UINT_TYPE)) {
                ii[w[1]].flags |= F_CONST, ii[w[1]].value = w[2];
                if (!zero && w[2] == 0 && w[0] == uint_t) zero = w[1];
            }
            break;
        case OP_CONSTANT_TRUE:
            if (nw >= 2 && w[1] < bound) ii[w[1]].flags |= F_TRUE;
            break;
        case OP_CONSTANT_FALSE:
            if (nw >= 2 && w[1] < bound) ii[w[1]].flags |= F_FALSE;
            break;
        case OP_CONSTANT_NULL:
            if (!first_fn && nw == 2 && w[0] < bound && w[1] < bound && (ii[w[0]].flags & F_UINT_TYPE)) ii[w[1]].flags |= F_CONST, ii[w[1]].value = 0;
            break;
        case OP_FUNCTION:
            if (!first_fn) first_fn = i;
            break;
        default:
            break;
        }
        /* Function / Private pointers (the proof lets a loop write them) */
        switch (op) {
        case OP_VARIABLE:
            if (nw >= 3 && w[1] < bound && (w[2] == 6 || w[2] == 7)) ii[w[1]].flags |= F_LOCAL;
            break;
        case OP_ACCESS_CHAIN:
        case OP_IN_BOUNDS_ACCESS_CHAIN:
        case OP_PTR_ACCESS_CHAIN:
        case OP_IN_BOUNDS_PTR_ACCESS_CHAIN:
        case OP_COPY_OBJECT:
            if (nw >= 3 && w[1] < bound && w[2] < bound && (ii[w[2]].flags & F_LOCAL)) ii[w[1]].flags |= F_LOCAL;
            break;
        default:
            break;
        }
        /* Workgroup pointers; LocalInvocationId.x */
        switch (op) {
        case OP_VARIABLE:
        case OP_ACCESS_CHAIN:
        case OP_IN_BOUNDS_ACCESS_CHAIN:
        case OP_PTR_ACCESS_CHAIN:
        case OP_IN_BOUNDS_PTR_ACCESS_CHAIN:
        case OP_COPY_OBJECT:
        case OP_PHI:
            if (nw >= 2 && w[0] < bound && w[1] < bound && (ii[w[0]].flags & F_WG_TYPE)) ii[w[1]].flags |= F_WG;
            break;
        default:
            break;
        }
        if ((op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN) && nw == 4 && w[1] < bound && w[2] < bound && w[3] < bound &&
            (ii[w[2]].flags & F_LIID) && (ii[w[3]].flags & F_CONST) && ii[w[3]].value == 0)
            ii[w[1]].flags |= F_LIID_X_PTR;
        if (op == OP_LOAD && nw >= 3 && w[1] < bound && w[2] < bound) {
            if (ii[w[2]].flags & F_LIID_X_PTR) ii[w[1]].flags |= F_TID;
            if (ii[w[2]].flags & F_LIID) ii[w[1]].flags |= F_LIID_VEC;
        }
        if (op == OP_COMPOSITE_EXTRACT && nw == 4 && w[1] < bound && w[2] < bound && (ii[w[2]].flags & F_LIID_VEC) && w[3] == 0)
            ii[w[1]].flags |= F_TID;
        /* where each value of the functions is defined: an instruction's w[1] is its result, or (in
         * one without a result) an id it uses, which comes after the id's definition in a
         * structured function's layout: the first is the definition. Branches and merges name
         * blocks further on, and are left out. */
        if (first_fn && nw >= 2 && w[1] < bound && !ii[w[1]].def && op != OP_LOOP_MERGE && op != OP_BRANCH &&
            op != OP_BRANCH_CONDITIONAL && op != OP_SWITCH && op != OP_LABEL && op != OP_FUNCTION_END)
            ii[w[1]].def = i;
        if (op == OP_LABEL && nw >= 1 && w[0] < bound) ii[w[0]].def = i;
        i += len;
    }
    for (int k = 0; k < 3; k++)
        if (ls_id[k] && ls_id[k] < bound && (ii[ls_id[k]].flags & F_CONST)) ls[k] = ii[ls_id[k]].value;
    if (nentries != 1 || !first_fn || !uint_t || ls[0] < 2 || ls[1] != 1 || ls[2] != 1) goto out;
    uint32_t W = ls[0];
    /* automatic: the ballot word is 32 bits wide, and only a group wider than the hardware's subgroups can be split */
    if (proof && (W != 32 || (subgroup && W <= subgroup))) goto out;

    /* 2: the entry point's function */
    size_t fstart = 0, fend = 0;
    for (size_t i = first_fn; i < n; i += code[i] >> 16) {
        uint32_t op = code[i] & 0xffff;
        if (op == OP_FUNCTION && !fstart && code[i + 2] == entry) fstart = i;
        else if (op == OP_FUNCTION_END && fstart) {
            fend = i;
            break;
        }
    }
    if (!fstart) goto out;
    size_t label_at = 0;
    size_t outer_h[64], outer_e[64];
    unsigned nouter = 0;
    for (size_t i = fstart; i < fend; i += code[i] >> 16) {
        uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
        const uint32_t *w = code + i + 1;
        if (op == OP_LABEL) label_at = i;
        if (op != OP_LOOP_MERGE || len < 3) continue;
        uint32_t merge = w[0];
        if (merge >= bound || !ii[merge].def || ii[merge].def <= i) continue;
        size_t lend = ii[merge].def;
        /* nested in an earlier loop (a value could leave through its header phi, and its next iteration sees shared memory) */
        int nested = 0;
        for (unsigned q = 0; q < nouter; q++)
            if (outer_h[q] < label_at && lend <= outer_e[q]) nested = 1;
        if (nouter < 64) outer_h[nouter] = label_at, outer_e[nouter++] = lend;
        else nested = 1;
        /* the induction phi: i = OpPhi(tid, pre; i + W, back) in the header */
        size_t phi_at = 0, add_at = 0;
        uint32_t phi = 0, pre = 0, back = 0;
        for (size_t k = label_at + 2; k < i; k += code[k] >> 16) {
            uint32_t o = code[k] & 0xffff, l = code[k] >> 16;
            const uint32_t *p = code + k + 1;
            if (o != OP_PHI || l != 7 || p[0] != uint_t) continue;
            for (int s = 0; s < 2; s++) {
                uint32_t t = p[2 + 2 * s], x = p[4 - 2 * s];
                if (t >= bound || x >= bound || !(ii[t].flags & F_TID) || !ii[x].def) continue;
                const uint32_t *a = code + ii[x].def + 1;
                if ((code[ii[x].def] & 0xffff) != OP_IADD || (code[ii[x].def] >> 16) != 5) continue;
                uint32_t other = a[2] == p[1] ? a[3] : a[3] == p[1] ? a[2] : 0;
                if (!other || other >= bound || !(ii[other].flags & F_CONST) || ii[other].value != W) continue;
                phi = p[1], phi_at = k, add_at = ii[x].def, pre = p[3 + 2 * s], back = p[5 - 2 * s];
            }
            if (phi) break;
        }
        if (!phi) continue;
        {
            size_t lw = 0;
            for (size_t k = label_at; k < lend; k += code[k] >> 16)
                if (wg_access(ii, bound, code[k] & 0xffff, code + k + 1, code[k] >> 16)) lw = k;
            edit eb;
            memset(&eb, 0, sizeof(eb));
            /* shape B (dxil-spirv) has no past-the-end proof: preset/explicit lockstep only, never the auto mode's proven rewrite */
            if (!proof && lw && shape_b(code, ii, bound, fstart, fend, label_at, lend, code[label_at + 1], merge, w[1], phi, lw, &eb)) {
                if (ne == MAX_LOOPS) break;
                eb.phi_at = phi_at, eb.add_at = add_at, eb.pre_label = pre, eb.back_label = back;
                ed[ne++] = eb;
                continue;
            }
        }
        /* the loop's body (layout order, header to merge): its Workgroup accesses, its ways out */
        size_t last_wg = 0, test_at = 0, cmp_operand = 0;
        int bad = 0, exits = 0;
        uint32_t blk = 0, exit_blk = 0, nvl = 0;
        size_t blk_at = 0;
        for (size_t k = label_at; k < lend && !bad; k += code[k] >> 16) {
            uint32_t o = code[k] & 0xffff, l = code[k] >> 16;
            const uint32_t *p = code + k + 1;
            if (o == OP_LABEL) blk = p[0], blk_at = k;
            if (wg_access(ii, bound, o, p, l)) last_wg = k;
            if (is_exit_op(o)) bad = 1;
            if (o == OP_BRANCH && p[0] == merge) {
                /* a block that is only the way out */
                if (k != blk_at + 2 || exit_blk) bad = 1;
                exit_blk = blk, exits++;
            }
            if (o == OP_BRANCH_CONDITIONAL && l >= 4 && (p[1] == merge || p[2] == merge)) bad = 1;
            if (o == OP_SWITCH)
                for (uint32_t q = 1; q < l - 1; q += 2)
                    if (p[q] == merge) bad = 1;
        }
        if (bad || exits != 1 || !last_wg) {
            if (!proof && last_wg) (*rejected)++; /* a strided loop with shared accesses of neither shape (logged by the caller) */
            continue;
        }
        /* the test that leads there: OpBranchConditional c exit_blk other, c = (n <= i) or (i >= n) */
        int ntests = 0;
        for (size_t k = label_at; k < lend; k += code[k] >> 16) {
            uint32_t o = code[k] & 0xffff, l = code[k] >> 16;
            const uint32_t *p = code + k + 1;
            if (o == OP_BRANCH && p[0] == exit_blk) bad = 1;
            if (o == OP_SWITCH)
                for (uint32_t q = 1; q < l - 1; q += 2)
                    if (p[q] == exit_blk) bad = 1;
            if (o != OP_BRANCH_CONDITIONAL || l < 4 || (p[1] != exit_blk && p[2] != exit_blk)) continue;
            ntests++;
            if (p[1] != exit_blk || p[0] >= bound || !ii[p[0]].def) {
                bad = 1;
                continue;
            }
            size_t c = ii[p[0]].def;
            uint32_t co = code[c] & 0xffff;
            const uint32_t *cw = code + c + 1;
            if ((code[c] >> 16) != 5) {
                bad = 1;
                continue;
            }
            /* the test is used by the branch alone (it changes for every invocation but 0) */
            unsigned uses = 0;
            for (size_t u = fstart; u < fend; u += code[u] >> 16)
                for (uint32_t q = 1; q < (code[u] >> 16); q++) uses += code[u + q] == p[0] && u != c;
            if (uses != 1) {
                bad = 1;
                continue;
            }
            uint32_t nv = 0;
            if (co == OP_ULESS_THAN_EQUAL && cw[3] == phi) nv = cw[2], cmp_operand = c + 4;
            else if (co == OP_UGREATER_THAN_EQUAL && cw[2] == phi) nv = cw[3], cmp_operand = c + 3;
            /* n: from before the loop */
            if (!nv || nv >= bound || !((ii[nv].flags & F_CONST) || (ii[nv].def && ii[nv].def < label_at))) bad = 1;
            test_at = k;
            nvl = nv;
        }
        if (bad || ntests != 1 || test_at < last_wg) {
            if (!proof) (*rejected)++;
            continue;
        }
        if (proof && (nested || !past_end_inert(code, ii, bound, fend, label_at, lend, phi, code[add_at + 2], nvl, i))) {
            (*rejected)++;
            continue;
        }
        if (ne == MAX_LOOPS) break;
        ed[ne++] = (edit){phi_at, add_at, cmp_operand, pre, back, 0, 0, 0, 0, 0, 0, 0, 0};
    }
    if (!ne) goto out;

    /* 3 */
    uint32_t next = bound;
    uint32_t pre_c[4];
    unsigned npre = 0;
    if (!zero) {
        zero = next++;
        pre_c[npre++] = (4u << 16) | OP_CONSTANT, pre_c[npre++] = uint_t, pre_c[npre++] = zero, pre_c[npre++] = 0;
    }
    for (unsigned k = 0; k < ne; k++) {
        ed[k].phi_new = next++;
        ed[k].add_new = next++;
        if (ed[k].br_at) ed[k].cmp_new = next++;
    }
    if (next > MAX_BOUND) {
        *why = "id bound out of range";
        rc = -1;
        goto out;
    }
    uint32_t *o = malloc((n + npre + 17 * ne) * 4);
    if (!o) {
        *why = "out of memory";
        rc = -1;
        goto out;
    }
    memcpy(o, code, first_fn * 4);
    size_t p = first_fn;
    memcpy(o + p, pre_c, npre * 4);
    p += npre;
    for (size_t i = first_fn; i < n;) {
        uint32_t len = code[i] >> 16;
        for (unsigned k = 0; k < ne; k++)
            if (ed[k].br_at == i) { /* shape B: the new test right before the continue block's branch */
                o[p++] = (5u << 16) | ed[k].cmp_op, o[p++] = ed[k].cmp_type, o[p++] = ed[k].cmp_new;
                o[p++] = ed[k].cmp_a ? ed[k].cmp_a : ed[k].phi_new, o[p++] = ed[k].cmp_b ? ed[k].cmp_b : ed[k].phi_new;
            }
        size_t at = p;
        memcpy(o + p, code + i, len * 4);
        p += len;
        for (unsigned k = 0; k < ne; k++)
            if (ed[k].br_at == i) o[at + 1] = ed[k].cmp_new;
        for (unsigned k = 0; k < ne; k++) {
            if (!ed[k].br_at && ed[k].cmp_operand >= i && ed[k].cmp_operand < i + len) o[at + (ed[k].cmp_operand - i)] = ed[k].phi_new;
            if (ed[k].phi_at == i) {
                o[p++] = (7u << 16) | OP_PHI, o[p++] = uint_t, o[p++] = ed[k].phi_new;
                o[p++] = zero, o[p++] = ed[k].pre_label, o[p++] = ed[k].add_new, o[p++] = ed[k].back_label;
            }
            if (ed[k].add_at == i) {
                const uint32_t *a = code + i + 1;
                uint32_t c = (ii[a[2]].flags & F_CONST) && ii[a[2]].value == W ? a[2] : a[3];
                o[p++] = (5u << 16) | OP_IADD, o[p++] = uint_t, o[p++] = ed[k].add_new, o[p++] = ed[k].phi_new, o[p++] = c;
            }
        }
        i += len;
    }
    o[3] = next;
    *out = o;
    *out_size = p * 4;
    *loops = ne;
    for (unsigned k = 0; k < ne; k++) last_shape_b += ed[k].br_at != 0;
    if (bphis)
        for (unsigned k = 0; k < ne; k++) bphis[k] = ed[k].phi_new;
    rc = 1;
out:
    free(ii);
    return rc;
}

int vkb_spv_lockstep_loops(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *loops, const char **why)
{
    unsigned rej;
    return vkb_spv_lockstep_loops_ex(code, size, out, out_size, loops, &rej, why);
}

int vkb_spv_lockstep_loops_ex(const uint32_t *code, size_t size, uint32_t **out, size_t *out_size, unsigned *loops, unsigned *left,
                              const char **why)
{
    *left = 0;
    return lockstep_core(code, size, out, out_size, loops, left, why, 0, 0, NULL);
}

int vkb_spv_lockstep_auto(const uint32_t *code, size_t size, unsigned subgroup, uint32_t **out, size_t *out_size, unsigned *loops,
                          uint32_t *bphis, unsigned *rejected, const char **why)
{
    return lockstep_core(code, size, out, out_size, loops, rejected, why, 1, subgroup, bphis);
}

/* Do the rewritten loops (their new phis bphis) have a control barrier between every shared write and later read, and from a read to the
 * next iteration's write? The proof counts on it (an iteration in which the group is past the end must see its own zero store, nobody
 * else's late OR), and shm_barrier only puts control barriers into loops it finds uniform (n the same for the group). */
int vkb_spv_lockstep_barriers_ok(const uint32_t *code, size_t size, const uint32_t *bphis, unsigned nb)
{
    size_t n = size / 4;
    if (n < 5 || code[0] != 0x07230203u || !code[3] || code[3] > MAX_BOUND) return 0;
    uint32_t bound = code[3];
    uint32_t *val = calloc(bound, 4), *base = calloc(bound, 4);
    uint8_t *isc = calloc(bound, 1), *rd = calloc(bound, 1), *dwp = calloc(bound, 1), *dwa = calloc(bound, 1);
    int ok = val && base && isc && rd && dwp && dwa;
    for (size_t i = 5; ok && i < n;) {
        uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
        if (!len || i + len > n) ok = 0;
        else {
            const uint32_t *w = code + i + 1;
            if (op == OP_CONSTANT && len == 4 && w[1] < bound) isc[w[1]] = 1, val[w[1]] = w[2];
            if (op == OP_VARIABLE && len >= 4 && w[1] < bound && w[2] == SC_WORKGROUP) base[w[1]] = w[1];
            if ((op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN || op == OP_COPY_OBJECT) && len >= 4 && w[1] < bound && w[2] < bound)
                base[w[1]] = base[w[2]];
            i += len;
        }
    }
    for (unsigned b = 0; ok && b < nb; b++) {
        size_t ph = 0;
        for (size_t i = 5; i < n; i += code[i] >> 16)
            if ((code[i] & 0xffff) == OP_PHI && code[i] >> 16 >= 5 && code[i + 2] == bphis[b]) {
                ph = i;
                break;
            }
        if (!ph) {
            ok = 0;
            break;
        }
        size_t hdr = 0, mer = 0, end = 0;
        for (size_t i = 5; i < ph; i += code[i] >> 16)
            if ((code[i] & 0xffff) == OP_LABEL) hdr = i;
        for (size_t i = ph; i < n; i += code[i] >> 16)
            if ((code[i] & 0xffff) == OP_LOOP_MERGE) {
                mer = i;
                break;
            }
        if (!hdr || !mer) {
            ok = 0;
            break;
        }
        for (size_t i = mer; i < n; i += code[i] >> 16)
            if ((code[i] & 0xffff) == OP_LABEL && code[i + 1] == code[mer + 1]) {
                end = i;
                break;
            }
        if (!end) {
            ok = 0;
            break;
        }
        memset(rd, 0, bound), memset(dwp, 0, bound), memset(dwa, 0, bound);
        unsigned nbar = 0;
        for (int pass = 0; ok && pass < 2; pass++) { /* the second pass starts with what the first left: the iteration after */
            unsigned depth = 0, stack[64];
            for (size_t i = hdr; ok && i < end; i += code[i] >> 16) {
                uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
                const uint32_t *w = code + i + 1;
                if (op == OP_LABEL)
                    while (depth && stack[depth - 1] == w[0]) depth--;
                if (op == 247 && depth < 64) stack[depth++] = w[0];
                if (op == OP_FUNCTION_CALL) ok = 0;
                if (op == 224 && len == 4 && w[0] < bound && w[2] < bound && isc[w[0]] && isc[w[2]] && val[w[0]] == 2 && (val[w[2]] & 0x100) &&
                    (val[w[2]] & 0xe) && depth == 0)
                    memset(rd, 0, bound), memset(dwp, 0, bound), memset(dwa, 0, bound), nbar++;
                uint32_t vp = 0;
                int is_rd = 0, is_wp = 0, is_wa = 0;
                if ((op == OP_LOAD || op == OP_ATOMIC_LOAD) && len >= 4 && w[2] < bound && base[w[2]]) vp = base[w[2]], is_rd = 1;
                else if ((op == OP_STORE || op == OP_ATOMIC_STORE) && w[0] < bound && base[w[0]]) vp = base[w[0]], is_wp = 1;
                else if (op >= 229 && op <= 242 && len >= 6 && w[2] < bound && base[w[2]]) vp = base[w[2]], is_wa = 1;
                else if ((op == OP_COPY_MEMORY || op == OP_COPY_MEMORY_SIZED) && len >= 3 && ((w[0] < bound && base[w[0]]) || (w[1] < bound && base[w[1]])))
                    ok = 0;
                else if ((op == OP_LOAD || op == OP_STORE || (op >= 227 && op <= 242)) && len >= 4) {
                    /* a shared pointer of unknown origin */
                    uint32_t pt = (op == OP_STORE || op == OP_ATOMIC_STORE) ? w[0] : w[2];
                    (void)pt;
                }
                if (is_rd && (dwp[vp] || dwa[vp])) ok = 0;
                if (is_wp && (rd[vp] || dwa[vp])) ok = 0;
                if (is_wa && (dwp[vp] || rd[vp])) ok = 0;
                if (is_rd) rd[vp] = 1;
                if (is_wp) dwp[vp] = 1;
                if (is_wa) dwa[vp] = 1;
            }
        }
        if (!nbar) ok = 0; /* no control barrier in the loop at all: its bound is not the same for the group */
    }
    free(val), free(base), free(isc), free(rd), free(dwp), free(dwa);
    return ok;
}
