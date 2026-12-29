/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * FCAP: one frame (or two) recorded whole, on a file trigger (DIAG, never shipped; off unless VKBRIDGE_FCAP=1 at the device's start).
 *
 * Why (RE4 remake on the Mali-G925 r49p1): ground/stairs not drawn at some spots, grass flicker, black dots, triangle outlines on a
 * face. Arms that remove our layers one by one ran out; the frame itself is recorded, so the question 'which pass should
 * have drawn the floor, did its draw run, with what count' is answered from data, not guessed. Earlier probes (fistage v1-v5) saw one
 * kind of output each; this one keeps everything of the frame's command buffers.
 *
 * Arming: VKBRIDGE_FCAP=1 (VKBRIDGE_FCAP_PROC=<comm> narrows it to one process). It turns the chain probe's descriptor tracking on
 * (server_chainprobe.c: every descriptor write/copy kept, heap indices resolved). Nothing is captured until <cache dir>/capture-now
 * exists (looked at, at most every 250 ms, at each frame tick and each recording's start). The file is renamed capture-used-<n>; a
 * number in it (or VKBRIDGE_FCAP_FRAMES) = frames to capture (1 or 2). The capture opens at the next frame tick: the server's
 * vkbAcquireSignal (each swapchain acquire; VKBRIDGE_FCAP_TICK=submit makes each queue submit a tick instead), or 1 s after the
 * trigger with no tick, a timer of VKBRIDGE_FCAP_MS (default 40) per frame. Every command buffer whose recording is replayed while
 * the capture is open belongs to that frame (1 or 2).
 *
 * Kept per captured command buffer (events.jsonl, one JSON object a line, in recording order):
 *   cb      its sequence number, frame, handle, thread                  c       any other command (name)
 *   pass    a dynamic rendering / render pass: area, flags, each colour/depth/stencil attachment (view, image, format, size, mip,
 *           layer, layout, load/store op, clear value)
 *   draw    kind (draw/idx/ind/idxind/cnt/idxcnt), arguments, the graphics pipeline (client handle) + its vertex / fragment module
 *           (h-), index buffer, vertex buffers (+ strides from the pipeline), descriptor sets bound, push words, what the push
 *           words resolve to in the bound sets (heap index -> view/image/format or buffer/range, 'null' = written empty),
 *           push descriptors, 64-bit push words that hit a buffer device address, the dynamic state when it changed
 *   disp    the same for dispatches (group counts or the indirect buffer); resolved storage descriptors + the module's own access
 *           (read/written, from its SPIR-V) = the dispatch's write ranges
 *   x       transfers: copies, fills, updates, clears, blits, resolves with their destination ranges; bar image/buffer barriers
 *   pend    the pass's end: draws, the shot batch
 *   cbend   command count                     submit (queue, the captured command buffers in submit order)      frame ticks
 * At each pass end (not a suspending part), after the pass, the command buffer gets: a barrier (all writes -> transfer reads), each
 * attachment moved to TRANSFER_SRC_OPTIMAL, blitted NEAREST (same format) to at most VKBRIDGE_FCAP_W texels wide (default 320) or,
 * where the format cannot be blitted, copied every n-th row; the indirect draws' count words + first VKBRIDGE_FCAP_REC argument records
 * (default 128); then the attachment back in its layout, the batch's tag. With VKBRIDGE_FCAP_PROBE=x,y[;x,y..] (fractions of each
 * attachment, at most 4 points; 'probe=x,y;x,y' or 'noprobe' in capture-now overrides it for that capture) every draw of a dynamic rendering is followed by: end rendering, the texel under each point of each
 * attachment copied, begin again with LOAD (the draw that writes the void pixel is named). Indirect dispatch arguments are read at the
 * recording's end. A reader thread (no driver calls) writes, once the tags landed (or 8 s after the capture closed):
 *   <cache dir>/fcap/c<n>-<pid>/{events,shots,ind,probes,pipelines}.jsonl, shots/s<k>.bin (texels as the image holds them, tight
 *   rows, the shot's size) + s<k>.png (RGB preview: float/unorm clamped, depth min..max), done.txt last.
 * Budget: VKBRIDGE_FCAP_MB (default 256) of host-visible memory, made at the first trigger and kept until the device ends; shots past it
 * are listed as 'budget'. This CHANGES the frame's GPU work in the captured frames only; tools/fcap_analyze.py reads the folder.
 */
#define _GNU_SOURCE
#include "vkb_server.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FC_IMGS (1u << 17)
#define FC_VIEWS (1u << 17)
#define FC_BUFS (1u << 17)
#define FC_PIPES (1u << 16)
#define FC_MODS (1u << 17)
#define FC_RPS 4096u
#define FC_FBS 4096u
#define FC_ATT 9u /* 8 colour + depth/stencil */
#define FC_BATCHES (1u << 17)
#define FC_STAGE 64u
#define FC_PC 64u   /* push words kept */
#define FC_PD 16u   /* push descriptors kept per bind point */
#define FC_IND 1024u
#define FC_DIND 256u
#define FC_PTS 4u
#define FC_HITS 64u

typedef struct {
    uint64_t img;
    uint32_t fmt, w, h, d, mips, layers, samples, usage, type;
} fc_img;
typedef struct {
    uint64_t view, img;
    uint32_t fmt, mip, layer, nlayers;
} fc_view;
typedef struct {
    uint64_t buf, size, va;
    uint32_t usage;
} fc_buf;
typedef struct {
    uint64_t pipe;
    uint64_t vs, fs, cs, gs;
    uint8_t kind, topo, cull, front, dtest, dwrite, dcmp, rdisc, stest, nblend, lib, pad;
    uint8_t cwm[8], blend[8];
    uint32_t nstride, stride[8], dyn;
} fc_pipe;
typedef struct {
    uint64_t mod, h;
} fc_mod;
typedef struct {
    uint64_t h;
    uint32_t n, fmt[FC_ATT], fin[FC_ATT], load[FC_ATT], store[FC_ATT];
} fc_rp;
typedef struct {
    uint64_t h;
    uint32_t n, w, hgt;
    uint64_t view[FC_ATT];
} fc_fb;
typedef struct {
    uint64_t va, size, buf;
} fc_va;

/* reader-side records */
typedef struct {
    char name[4];
    uint64_t img, view;
    uint32_t fmt, w, h, mip, layer, sw, sh, mode, bpt, rowbytes, aspect;
    uint64_t off, bytes;
    char skip[24];
} fc_shot;
typedef struct {
    uint32_t draw, cmd, kind, has_count, stride, nrec, max;
    uint64_t coff, aoff;
} fc_indr;
typedef struct {
    char name[4];
    uint32_t fmt, pt, px, py, bpt;
    uint64_t off, img;
} fc_probe;
typedef struct {
    uint32_t kind; /* 1 pass shots, 2 draw probes, 3 dispatch-indirect args */
    uint32_t cap, cbseq, frame, pass, cmd, draw;
    uint64_t off; /* the batch's tag word */
    uint32_t tag;
    uint32_t nshot, nind, nprobe;
    fc_shot *shot;
    fc_indr *ind;
    fc_probe *probe;
} fc_batch;

typedef struct {
    uint64_t img;
    uint32_t fmt, w, h;
    VkImage im;
    VkDeviceMemory mem;
} fc_stage;

typedef struct fc_dev {
    int on;
    vkb_srv_table *t;
    pthread_mutex_t lk;
    /* low level (beneath the set names) */
    PFN_vkCreateImage n_ci;
    PFN_vkCreateImageView n_civ;
    PFN_vkCreateBuffer n_cb;
    PFN_vkGetBufferDeviceAddress n_bda;
    PFN_vkCreateRenderPass n_crp;
    PFN_vkCreateRenderPass2 n_crp2;
    PFN_vkCreateFramebuffer n_cfb;
    PFN_vkCmdBindDescriptorSets n_bds;
    PFN_vkCmdBindDescriptorSets2 n_bds2;
    PFN_vkCmdPushConstants n_pc;
    PFN_vkCmdPushDescriptorSet n_pd;
    PFN_vkCmdBindVertexBuffers n_bvb;
    PFN_vkCmdBindVertexBuffers2 n_bvb2;
    PFN_vkCmdBindIndexBuffer n_bib;
    PFN_vkCmdBindIndexBuffer2 n_bib2;
    PFN_vkCmdDraw n_d;
    PFN_vkCmdDrawIndexed n_di;
    PFN_vkCmdDrawIndirect n_dind;
    PFN_vkCmdDrawIndexedIndirect n_diind;
    PFN_vkCmdDrawIndirectCount n_dcnt;
    PFN_vkCmdDrawIndexedIndirectCount n_dicnt;
    PFN_vkCmdDispatch n_disp;
    PFN_vkCmdDispatchBase n_dispb;
    PFN_vkCmdDispatchIndirect n_dispi;
    PFN_vkCmdBeginRendering n_bdr;
    PFN_vkCmdEndRendering n_edr;
    PFN_vkCmdBeginRenderPass n_brp;
    PFN_vkCmdBeginRenderPass2 n_brp2;
    PFN_vkCmdEndRenderPass n_erp;
    PFN_vkCmdEndRenderPass2 n_erp2;
    PFN_vkCmdCopyBuffer n_cpb;
    PFN_vkCmdCopyBuffer2 n_cpb2;
    PFN_vkCmdFillBuffer n_fill;
    PFN_vkCmdUpdateBuffer n_upd;
    PFN_vkCmdCopyBufferToImage n_cbi;
    PFN_vkCmdCopyBufferToImage2 n_cbi2;
    PFN_vkCmdCopyImage n_cpi;
    PFN_vkCmdCopyImage2 n_cpi2;
    PFN_vkCmdBlitImage n_blit;
    PFN_vkCmdBlitImage2 n_blit2;
    PFN_vkCmdClearColorImage n_clc;
    PFN_vkCmdClearDepthStencilImage n_clds;
    PFN_vkCmdClearAttachments n_cla;
    PFN_vkCmdPipelineBarrier n_pb;
    PFN_vkCmdPipelineBarrier2 n_pb2;
    PFN_vkCmdBeginQuery n_bq;
    PFN_vkCmdEndQuery n_eq;
    PFN_vkCmdSetViewport n_svp;
    PFN_vkCmdSetScissor n_ssc;
    PFN_vkCmdSetViewportWithCount n_svpc;
    PFN_vkCmdSetScissorWithCount n_sscc;
    PFN_vkCmdSetCullMode n_scull;
    PFN_vkCmdSetFrontFace n_sff;
    PFN_vkCmdSetDepthTestEnable n_sdt;
    PFN_vkCmdSetDepthWriteEnable n_sdw;
    PFN_vkCmdSetDepthCompareOp n_sdc;
    PFN_vkCmdSetStencilTestEnable n_sst;
    PFN_vkCmdSetPrimitiveTopology n_stopo;
    PFN_vkCmdSetRasterizerDiscardEnable n_srd;
    PFN_vkCmdSetColorWriteMaskEXT n_scwm;
    /* outermost (the client's handles and the game's SPIR-V) */
    PFN_vkCreateShaderModule o_csm;
    PFN_vkCreateGraphicsPipelines o_cgp;
    PFN_vkCreateComputePipelines o_ccp;
    /* capture state (lk) */
    int state; /* 0 idle, 3 armed, 1 open, 2 closed (draining) */
    int timer;
    uint32_t cap, frames, frame, cbseq, active;
    uint64_t armed_ns, closed_ns, last_look_ns, last_tick_ns;
    char dir[640];
    FILE *ev;
    /* ring */
    VkBuffer ring;
    VkDeviceMemory rmem;
    volatile uint8_t *rmap;
    uint64_t rsize, rnext;
    int rfailed;
    uint32_t tagseq;
    fc_batch *bat;
    uint32_t nbat;
    uint32_t budget_skips, shots, probes, inds;
    fc_stage stage[FC_STAGE];
    uint32_t nstage;
    uint8_t blit_ok[256]; /* 0 unknown, 1 yes, 2 no */
    uint32_t mtype_dev;
} fc_dev;

static fc_dev *fdevs[VKB_MAX_TABLES];
int vkb_fcap_any;
static fc_img *itab;
static fc_view *vtab;
static fc_buf *btab;
static fc_pipe *ptab;
static fc_mod *mtab;
static fc_rp *rptab;
static fc_fb *fbtab;
static fc_va *vas;
static uint32_t nvas, cvas;
static int vas_sorted;
static pthread_mutex_t glk = PTHREAD_MUTEX_INITIALIZER; /* the tables above */
static int reader_up;
static uint32_t fc_w = 320, fc_rec = 128, fc_mb = 256, fc_ms = 40, fc_frames_def = 1, fc_span = 8, fc_tick_submit;
static uint32_t fc_npts, fc_npts_env, fc_probe_max = 20000;
static float fc_pts[FC_PTS][2], fc_pts_env[FC_PTS][2];
static uint32_t pts_parse(const char *q, float (*pts)[2])
{
    uint32_t n = 0;
    while (q && *q && n < FC_PTS) {
        float a, b;
        if (sscanf(q, "%f,%f", &a, &b) == 2 && a >= 0 && a < 1 && b >= 0 && b < 1) pts[n][0] = a, pts[n][1] = b, n++;
        q = strpbrk(q, "; \n");
        if (!q || *q != ';') break;
        q++;
    }
    return n;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint32_t hslot(uint64_t h, uint32_t n) { return (uint32_t)((h * 0x9E3779B97F4A7C15ull) >> 40) & (n - 1); }

#define FIND(name, type, tab, key, N)                                                                                                   \
    static type *name(uint64_t k, int make)                                                                                             \
    {                                                                                                                                   \
        if (!tab || !k) return NULL;                                                                                                    \
        uint32_t s = hslot(k, N);                                                                                                       \
        for (uint32_t i = 0; i < 64; i++) {                                                                                             \
            type *e = &tab[(s + i) & (N - 1)];                                                                                          \
            if (e->key == k) return e;                                                                                                  \
            if (!e->key) return make ? (memset(e, 0, sizeof(*e)), e->key = k, e) : NULL;                                                \
        }                                                                                                                               \
        if (!make) return NULL;                                                                                                         \
        type *e = &tab[s];                                                                                                              \
        memset(e, 0, sizeof(*e)), e->key = k;                                                                                           \
        return e;                                                                                                                       \
    }
FIND(ifind, fc_img, itab, img, FC_IMGS)
FIND(vfind, fc_view, vtab, view, FC_VIEWS)
FIND(bfind, fc_buf, btab, buf, FC_BUFS)
FIND(pfind, fc_pipe, ptab, pipe, FC_PIPES)
FIND(mfind, fc_mod, mtab, mod, FC_MODS)
FIND(rpfind, fc_rp, rptab, h, FC_RPS)
FIND(fbfind, fc_fb, fbtab, h, FC_FBS)

/* ---------- formats ---------- */
/* bytes per texel of the copied aspect, 0 unknown; *dec: decode kind */
enum { D_U8 = 1, D_S8, D_UI8, D_U16, D_S16, D_F16, D_UI16, D_F32, D_UI32, D_1010102, D_2101010R, D_B10G11R11, D_E5, D_D24, D_BGR8 };
static uint32_t fmt_info(uint32_t f, uint32_t *dec, uint32_t *nc)
{
    uint32_t d = 0, n = 1, b = 0;
    switch (f) {
    case 9: case 15: d = D_U8, n = 1, b = 1; break;
    case 10: d = D_S8, b = 1; break;
    case 13: case 14: d = D_UI8, b = 1; break;
    case 16: case 22: d = D_U8, n = 2, b = 2; break;
    case 17: d = D_S8, n = 2, b = 2; break;
    case 20: case 21: d = D_UI8, n = 2, b = 2; break;
    case 37: case 43: d = D_U8, n = 4, b = 4; break;
    case 38: d = D_S8, n = 4, b = 4; break;
    case 41: case 42: d = D_UI8, n = 4, b = 4; break;
    case 44: case 50: d = D_BGR8, n = 4, b = 4; break;
    case 51: case 57: d = D_U8, n = 4, b = 4; break;
    case 58: d = D_2101010R, n = 4, b = 4; break;
    case 64: case 68: d = D_1010102, n = 4, b = 4; break;
    case 70: case 124: d = D_U16, n = 1, b = 2; break;
    case 71: d = D_S16, b = 2; break;
    case 74: case 75: d = D_UI16, b = 2; break;
    case 76: d = D_F16, b = 2; break;
    case 77: d = D_U16, n = 2, b = 4; break;
    case 78: d = D_S16, n = 2, b = 4; break;
    case 81: case 82: d = D_UI16, n = 2, b = 4; break;
    case 83: d = D_F16, n = 2, b = 4; break;
    case 91: d = D_U16, n = 4, b = 8; break;
    case 92: d = D_S16, n = 4, b = 8; break;
    case 95: case 96: d = D_UI16, n = 4, b = 8; break;
    case 97: d = D_F16, n = 4, b = 8; break;
    case 98: case 99: d = D_UI32, n = 1, b = 4; break;
    case 100: case 126: d = D_F32, n = 1, b = 4; break;
    case 101: case 102: d = D_UI32, n = 2, b = 8; break;
    case 103: d = D_F32, n = 2, b = 8; break;
    case 107: case 108: d = D_UI32, n = 4, b = 16; break;
    case 109: d = D_F32, n = 4, b = 16; break;
    case 122: d = D_B10G11R11, n = 3, b = 4; break;
    case 123: d = D_E5, n = 3, b = 4; break;
    case 125: case 129: d = D_D24, n = 1, b = 4; break;
    case 130: d = D_F32, n = 1, b = 4; break; /* D32_SFLOAT_S8_UINT: its depth aspect */
    case 127: d = D_UI8, n = 1, b = 1; break;
    default: break;
    }
    if (dec) *dec = d;
    if (nc) *nc = n;
    return b;
}
static int is_ds(uint32_t f) { return f >= VK_FORMAT_D16_UNORM && f <= VK_FORMAT_D32_SFLOAT_S8_UINT; }
static uint32_t ds_aspects(uint32_t f)
{
    if (f == VK_FORMAT_S8_UINT) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D32_SFLOAT) return VK_IMAGE_ASPECT_DEPTH_BIT;
    return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
}
static float h2f(uint16_t h)
{
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, o;
    if (!e) {
        if (!m) o = s;
        else {
            e = 127 - 15 + 1;
            while (!(m & 1024)) m <<= 1, e--;
            o = s | e << 23 | (m & 1023) << 13;
        }
    } else if (e == 31) o = s | 0x7f800000u | m << 13;
    else o = s | (e + 112) << 23 | m << 13;
    float f;
    memcpy(&f, &o, 4);
    return f;
}
static float uf(uint32_t v, int mb, int eb)
{
    uint32_t m = v & ((1u << mb) - 1), e = v >> mb & ((1u << eb) - 1);
    if (!e) return ldexpf((float)m, -14 - mb);
    if (e == 31) return m ? NAN : INFINITY;
    return ldexpf(1.0f + (float)m / (float)(1u << mb), (int)e - 15);
}
/* one texel -> up to 4 values */
static uint32_t decode(uint32_t fmt, const uint8_t *p, double *o)
{
    uint32_t dec, nc;
    if (!fmt_info(fmt, &dec, &nc)) return 0;
    uint32_t u;
    switch (dec) {
    case D_U8: for (uint32_t i = 0; i < nc; i++) o[i] = p[i] / 255.0; break;
    case D_BGR8: o[0] = p[2] / 255.0, o[1] = p[1] / 255.0, o[2] = p[0] / 255.0, o[3] = p[3] / 255.0; break;
    case D_S8: for (uint32_t i = 0; i < nc; i++) o[i] = ((int8_t)p[i]) / 127.0; break;
    case D_UI8: for (uint32_t i = 0; i < nc; i++) o[i] = p[i]; break;
    case D_U16: for (uint32_t i = 0; i < nc; i++) { uint16_t v; memcpy(&v, p + 2 * i, 2); o[i] = v / 65535.0; } break;
    case D_S16: for (uint32_t i = 0; i < nc; i++) { int16_t v; memcpy(&v, p + 2 * i, 2); o[i] = v / 32767.0; } break;
    case D_UI16: for (uint32_t i = 0; i < nc; i++) { uint16_t v; memcpy(&v, p + 2 * i, 2); o[i] = v; } break;
    case D_F16: for (uint32_t i = 0; i < nc; i++) { uint16_t v; memcpy(&v, p + 2 * i, 2); o[i] = h2f(v); } break;
    case D_F32: for (uint32_t i = 0; i < nc; i++) { float v; memcpy(&v, p + 4 * i, 4); o[i] = v; } break;
    case D_UI32: for (uint32_t i = 0; i < nc; i++) { uint32_t v; memcpy(&v, p + 4 * i, 4); o[i] = v; } break;
    case D_1010102:
        memcpy(&u, p, 4);
        o[0] = (u & 1023) / 1023.0, o[1] = (u >> 10 & 1023) / 1023.0, o[2] = (u >> 20 & 1023) / 1023.0, o[3] = (u >> 30) / 3.0;
        break;
    case D_2101010R:
        memcpy(&u, p, 4);
        o[2] = (u & 1023) / 1023.0, o[1] = (u >> 10 & 1023) / 1023.0, o[0] = (u >> 20 & 1023) / 1023.0, o[3] = (u >> 30) / 3.0;
        break;
    case D_B10G11R11:
        memcpy(&u, p, 4);
        o[0] = uf(u & 2047, 6, 5), o[1] = uf(u >> 11 & 2047, 6, 5), o[2] = uf(u >> 22, 5, 5);
        break;
    case D_E5: {
        memcpy(&u, p, 4);
        double sc = ldexp(1.0, (int)(u >> 27) - 15 - 9);
        o[0] = (u & 511) * sc, o[1] = (u >> 9 & 511) * sc, o[2] = (u >> 18 & 511) * sc;
        break;
    }
    case D_D24: memcpy(&u, p, 4); o[0] = (u & 0xffffff) / 16777215.0; break;
    default: return 0;
    }
    return nc;
}

/* ---------- PNG (stored deflate: no zlib in the server) ---------- */
static uint32_t crc_tab[256];
static void crc_init(void)
{
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        crc_tab[n] = c;
    }
}
static uint32_t crc(uint32_t c, const uint8_t *b, size_t n)
{
    c = ~c;
    for (size_t i = 0; i < n; i++) c = crc_tab[(c ^ b[i]) & 255] ^ (c >> 8);
    return ~c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v; }
static void chunk(FILE *f, const char *ty, const uint8_t *d, uint32_t n)
{
    uint8_t h[8];
    be32(h, n), memcpy(h + 4, ty, 4);
    fwrite(h, 1, 8, f);
    if (n) fwrite(d, 1, n, f);
    uint32_t c = crc(0, (const uint8_t *)ty, 4);
    c = crc(c, d, n);
    be32(h, c);
    fwrite(h, 1, 4, f);
}
static int png_rgb(const char *path, const uint8_t *rgb, uint32_t w, uint32_t h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ih[13];
    be32(ih, w), be32(ih + 4, h), ih[8] = 8, ih[9] = 2, ih[10] = ih[11] = ih[12] = 0;
    chunk(f, "IHDR", ih, 13);
    size_t raw = (size_t)h * (1 + 3 * (size_t)w), nb = (raw + 65534) / 65535;
    size_t zn = 2 + raw + 5 * nb + 4;
    uint8_t *z = malloc(zn), *line = malloc(raw);
    if (!z || !line) {
        free(z), free(line), fclose(f);
        return -1;
    }
    for (uint32_t y = 0; y < h; y++) line[(size_t)y * (1 + 3 * w)] = 0, memcpy(line + (size_t)y * (1 + 3 * w) + 1, rgb + (size_t)y * 3 * w, 3 * (size_t)w);
    size_t o = 0;
    z[o++] = 0x78, z[o++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw; i++) a = (a + line[i]) % 65521, b = (b + a) % 65521;
    for (size_t i = 0; i < raw || !i; i += 65535) {
        size_t n = raw - i < 65535 ? raw - i : 65535;
        z[o++] = i + n >= raw;
        z[o++] = n & 255, z[o++] = n >> 8, z[o++] = ~n & 255, z[o++] = (~n >> 8) & 255;
        memcpy(z + o, line + i, n), o += n;
        if (!raw) break;
    }
    be32(z + o, b << 16 | a), o += 4;
    chunk(f, "IDAT", z, (uint32_t)o);
    chunk(f, "IEND", NULL, 0);
    free(z), free(line);
    return fclose(f);
}

/* ---------- per-recording state (the replaying thread) ---------- */
typedef struct {
    uint64_t buf, off, cbuf, coff;
    uint32_t max, stride, kind, draw, cmd;
} fc_pind;
typedef struct {
    char name[4];
    uint64_t view, img;
    uint32_t fmt, layout, load, store, mip, layer, w, h, aspect;
} fc_att;
static __thread struct {
    int on;
    fc_dev *x;
    vkb_srv_table *t;
    VkCommandBuffer cb;
    uint32_t cap, seq, frame, cmd, ncmds;
    int self;
    char *b;
    size_t n, c;
    uint64_t sets[2][8];
    uint32_t dofs[2][8], ndofs[2];
    uint32_t pc[2][FC_PC];
    uint64_t pcm[2];
    struct {
        uint32_t set, bind, type;
        uint64_t obj, off, range;
    } pd[2][FC_PD];
    uint32_t npd[2];
    uint64_t vb[8], vbo[8], ib, ibo;
    uint32_t ibt;
    /* dynamic state */
    float vp[4], vpd[2];
    int32_t sc[4];
    int32_t cull, front, dt, dw, dc, st, topo, rd, cwm;
    int dyn_dirty;
    /* pass */
    int in_pass, kind, susp, probing, qactive;
    uint32_t pass, draws, natt;
    fc_att att[FC_ATT];
    VkRenderingInfo ri;
    VkRenderingAttachmentInfo rca[8], rda, rsa;
    int has_d, has_s;
    fc_pind ind[FC_IND];
    uint32_t nind, ind_over;
    fc_pind dind[FC_DIND];
    uint32_t ndind;
    uint32_t probes_done;
} fl;

static void ap(const char *f, ...)
{
    va_list a;
    va_start(a, f);
    int need = vsnprintf(NULL, 0, f, a);
    va_end(a);
    if (need < 0) return;
    if (fl.n + (size_t)need + 1 > fl.c) {
        size_t nc = fl.c ? fl.c : 1 << 16;
        while (nc < fl.n + (size_t)need + 1) nc *= 2;
        char *nb = realloc(fl.b, nc);
        if (!nb) return;
        fl.b = nb, fl.c = nc;
    }
    va_start(a, f);
    vsnprintf(fl.b + fl.n, fl.c - fl.n, f, a);
    va_end(a);
    fl.n += (size_t)need;
}

static int live(VkCommandBuffer cb) { return fl.on && !fl.self && cb == fl.cb; }
static fc_dev *cur(void)
{
    vkb_srv_table *t = vkb_srv_current_table();
    fc_dev *x = t && t->id < VKB_MAX_TABLES ? fdevs[t->id] : NULL;
    for (uint32_t i = 0; !x && i < VKB_MAX_TABLES; i++) x = fdevs[i];
    return x;
}
static fc_dev *devof(VkDevice d)
{
    vkb_srv_table *t = vkb_srv_current_table();
    if (t && t->id < VKB_MAX_TABLES && fdevs[t->id] && fdevs[t->id]->t && fdevs[t->id]->t->device == d) return fdevs[t->id];
    for (uint32_t i = 0; i < VKB_MAX_TABLES; i++)
        if (fdevs[i] && fdevs[i]->t && fdevs[i]->t->device == d) return fdevs[i];
    return cur();
}

/* ---------- file trigger, frames ---------- */
static void mkdirs(const char *p)
{
    char b[700];
    snprintf(b, sizeof(b), "%s", p);
    for (char *q = b + 1; *q; q++)
        if (*q == '/') *q = 0, mkdir(b, 0755), *q = '/';
    mkdir(b, 0755);
}

static int ring_make(fc_dev *x)
{
    if (x->ring) return 1;
    if (x->rfailed) return 0;
    vkb_srv_table *t = x->t;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, (VkDeviceSize)fc_mb << 20,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    VkMemoryRequirements mr;
    VkPhysicalDeviceMemoryProperties mp;
    uint32_t type = UINT32_MAX;
    void *map = NULL;
    t->real.vkGetPhysicalDeviceMemoryProperties(t->physical, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount && x->mtype_dev == 0; i++)
        if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) x->mtype_dev = i + 1;
    if (t->real.vkCreateBuffer(t->device, &bci, NULL, &x->ring) == VK_SUCCESS) {
        t->real.vkGetBufferMemoryRequirements(t->device, x->ring, &mr);
        for (int pass = 0; pass < 2 && type == UINT32_MAX; pass++)
            for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
                VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                             (pass ? 0 : VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) {
                    type = i;
                    break;
                }
            }
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, type};
        if (type != UINT32_MAX && t->real.vkAllocateMemory(t->device, &ai, NULL, &x->rmem) == VK_SUCCESS &&
            t->real.vkBindBufferMemory(t->device, x->ring, x->rmem, 0) == VK_SUCCESS &&
            t->real.vkMapMemory(t->device, x->rmem, 0, VK_WHOLE_SIZE, 0, &map) == VK_SUCCESS && map) {
            x->rmap = map, x->rsize = bci.size;
            VKB_INFO("fcap: device %u: %u MiB ring in memory type %u", t->id, fc_mb, type);
            return 1;
        }
    }
    if (x->rmem) t->real.vkFreeMemory(t->device, x->rmem, NULL);
    if (x->ring) t->real.vkDestroyBuffer(t->device, x->ring, NULL);
    x->ring = VK_NULL_HANDLE, x->rmem = VK_NULL_HANDLE, x->rfailed = 1;
    VKB_WARN("fcap: device %u: the %u MiB ring could not be made; nothing is copied (events only)", t->id, fc_mb);
    return 0;
}

static void *reader(void *arg);
static void ev_write_locked(fc_dev *x, const char *s, size_t n)
{
    if (x->ev && n) fwrite(s, 1, n, x->ev);
}

/* lk held */
static void open_cap(fc_dev *x, const char *src)
{
    x->state = 1, x->frame = 1;
    x->rnext = 0, x->nbat = 0, x->budget_skips = x->shots = x->probes = x->inds = 0;
    uint64_t n = now_ns();
    x->last_tick_ns = n;
    char line[160];
    int k = snprintf(line, sizeof(line), "{\"t\":\"frame\",\"f\":1,\"ns\":%llu,\"src\":\"%s\"}\n", (unsigned long long)n, src);
    ev_write_locked(x, line, (size_t)k);
    VKB_INFO("fcap: device %u: capture %u open (%s), %u frame(s) -> %s", x->t->id, x->cap, src, x->frames, x->dir);
}

static void tick_locked(fc_dev *x, const char *src)
{
    uint64_t n = now_ns();
    if (x->state == 3) {
        open_cap(x, src);
        return;
    }
    if (x->state != 1) return;
    x->last_tick_ns = n;
    if (++x->frame > x->frames) {
        x->state = 2, x->closed_ns = n;
        VKB_INFO("fcap: device %u: capture %u closed after %u frame(s); %u command buffer(s)", x->t->id, x->cap, x->frames, x->cbseq);
    }
    char line[160];
    int k = snprintf(line, sizeof(line), "{\"t\":\"frame\",\"f\":%u,\"ns\":%llu,\"src\":\"%s\"}\n", x->frame, (unsigned long long)n, src);
    ev_write_locked(x, line, (size_t)k);
}

/* lk held: the trigger file */
static void look(fc_dev *x)
{
    if (x->state != 0) return;
    uint64_t n = now_ns();
    if (n - x->last_look_ns < 250000000ull) return;
    x->last_look_ns = n;
    const char *dir = vkb_pcache_dir();
    char p[640], u[700];
    snprintf(p, sizeof(p), "%s/capture-now", dir && *dir ? dir : ".");
    struct stat st;
    if (stat(p, &st) != 0) return;
    uint32_t frames = fc_frames_def;
    char body[256] = "";
    FILE *f = fopen(p, "r");
    if (f) {
        size_t nb = fread(body, 1, sizeof(body) - 1, f);
        body[nb] = 0;
        fclose(f);
        int v = atoi(body);
        if (v >= 1 && v <= 4) frames = (uint32_t)v;
    }
    /* the points for this capture: 'probe=x,y;x,y' in the file, 'noprobe' none, else VKBRIDGE_FCAP_PROBE */
    fc_npts = fc_npts_env;
    memcpy(fc_pts, fc_pts_env, sizeof(fc_pts));
    if (strstr(body, "noprobe")) fc_npts = 0;
    else if (strstr(body, "probe=")) fc_npts = pts_parse(strstr(body, "probe=") + 6, fc_pts);
    x->cap++;
    snprintf(u, sizeof(u), "%s/capture-used-%u", dir && *dir ? dir : ".", x->cap);
    if (rename(p, u) != 0) unlink(p);
    if (!ring_make(x)) { /* events only */ }
    snprintf(x->dir, sizeof(x->dir), "%s/fcap/c%u-%d", dir && *dir ? dir : ".", x->cap, (int)getpid());
    char sd[700];
    snprintf(sd, sizeof(sd), "%s/shots", x->dir);
    mkdirs(sd);
    snprintf(sd, sizeof(sd), "%s/events.jsonl", x->dir);
    if (x->ev) fclose(x->ev);
    x->ev = fopen(sd, "w");
    x->frames = frames, x->frame = 0, x->cbseq = 0, x->state = 3, x->armed_ns = n, x->timer = 0;
    char line[400];
    int k = snprintf(line, sizeof(line),
                     "{\"t\":\"hdr\",\"cap\":%u,\"device\":%u,\"proc\":\"%s\",\"gpu\":\"%s\",\"frames\":%u,\"w\":%u,\"rec\":%u,\"mb\":%u,\"span\":%u,"
                     "\"tick\":\"%s\",\"probes\":%u}\n",
                     x->cap, x->t->id, x->t->proc ? x->t->proc->comm : "?", x->t->pd ? x->t->pd->name : "?", frames, fc_w, fc_rec, fc_mb, fc_span,
                     fc_tick_submit ? "submit" : "acquire", fc_npts);
    ev_write_locked(x, line, (size_t)k);
    for (uint32_t i = 0; i < fc_npts; i++) {
        k = snprintf(line, sizeof(line), "{\"t\":\"pt\",\"k\":%u,\"x\":%.5f,\"y\":%.5f}\n", i, fc_pts[i][0], fc_pts[i][1]);
        ev_write_locked(x, line, (size_t)k);
    }
    VKB_INFO("fcap: device %u: trigger found (%s): capture %u armed for %u frame(s)", x->t->id, p, x->cap, frames);
    if (!reader_up) {
        pthread_t th;
        if (pthread_create(&th, NULL, reader, NULL) == 0) pthread_detach(th), reader_up = 1;
    }
}

void vkb_fcap_tick(vkb_srv_table *t, int submit)
{
    fc_dev *x = t && t->id < VKB_MAX_TABLES ? fdevs[t->id] : NULL;
    if (!x || !x->on || (submit != (int)fc_tick_submit)) return;
    pthread_mutex_lock(&x->lk);
    look(x);
    if (x->state == 1 || x->state == 3) x->timer = 0, tick_locked(x, submit ? "submit" : "acquire");
    pthread_mutex_unlock(&x->lk);
}

/* ---------- ring batches ---------- */
/* reserve bytes in the ring (16-aligned); ~0: over budget */
static uint64_t rres(fc_dev *x, uint64_t n)
{
    n = (n + 15) & ~15ull;
    uint64_t o = __atomic_fetch_add(&x->rnext, n, __ATOMIC_RELAXED);
    if (!x->rmap || o + n > x->rsize) return ~0ull;
    return o;
}
static void bat_add(fc_dev *x, fc_batch *b)
{
    pthread_mutex_lock(&x->lk);
    if (!x->bat) x->bat = calloc(FC_BATCHES, sizeof(fc_batch));
    if (x->bat && x->nbat < FC_BATCHES) x->bat[x->nbat++] = *b;
    else free(b->shot), free(b->ind), free(b->probe);
    pthread_mutex_unlock(&x->lk);
}

static void bar_mem(vkb_dispatch *dt, VkCommandBuffer cb, VkPipelineStageFlags s, VkAccessFlags sa, VkPipelineStageFlags d, VkAccessFlags da)
{
    VkMemoryBarrier m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, sa, da};
    dt->vkCmdPipelineBarrier(cb, s, d, 0, 1, &m, 0, NULL, 0, NULL);
}
static void bar_img(vkb_dispatch *dt, VkCommandBuffer cb, VkImage im, uint32_t asp, uint32_t mip, uint32_t layer, uint32_t from, uint32_t to,
                    VkAccessFlags sa, VkAccessFlags da)
{
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, sa, da, (VkImageLayout)from, (VkImageLayout)to,
                              VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, im, {asp, mip, 1, layer, 1}};
    dt->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static void tag_end(fc_dev *x, vkb_dispatch *dt, VkCommandBuffer cb, fc_batch *b)
{
    bar_mem(dt, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    b->tag = __atomic_add_fetch(&x->tagseq, 1, __ATOMIC_RELAXED) | 0x80000000u;
    dt->vkCmdFillBuffer(cb, x->ring, b->off, 4, b->tag);
    bar_mem(dt, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);
}

static int blittable(fc_dev *x, uint32_t fmt)
{
    if (fmt >= 256) return 0;
    if (!x->blit_ok[fmt]) {
        VkFormatProperties fp;
        memset(&fp, 0, sizeof(fp));
        x->t->real.vkGetPhysicalDeviceFormatProperties(x->t->physical, (VkFormat)fmt, &fp);
        uint32_t need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
        x->blit_ok[fmt] = (fp.optimalTilingFeatures & need) == need ? 1 : 2;
    }
    return x->blit_ok[fmt] == 1;
}

/* a staging image of (fmt, w, h), made once; lk not held */
static VkImage stage_get(fc_dev *x, uint32_t fmt, uint32_t w, uint32_t h)
{
    pthread_mutex_lock(&x->lk);
    for (uint32_t i = 0; i < x->nstage; i++)
        if (x->stage[i].fmt == fmt && x->stage[i].w == w && x->stage[i].h == h) {
            VkImage r = x->stage[i].im;
            pthread_mutex_unlock(&x->lk);
            return r;
        }
    VkImage im = VK_NULL_HANDLE;
    if (x->nstage < FC_STAGE && x->mtype_dev) {
        vkb_srv_table *t = x->t;
        VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, (VkFormat)fmt, {w, h, 1}, 1, 1,
                                VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL,
                                VK_IMAGE_LAYOUT_UNDEFINED};
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (t->real.vkCreateImage(t->device, &ic, NULL, &im) == VK_SUCCESS) {
            VkMemoryRequirements mr;
            t->real.vkGetImageMemoryRequirements(t->device, im, &mr);
            VkPhysicalDeviceMemoryProperties mp;
            t->real.vkGetPhysicalDeviceMemoryProperties(t->physical, &mp);
            uint32_t ty = UINT32_MAX;
            for (uint32_t i = 0; i < mp.memoryTypeCount && ty == UINT32_MAX; i++)
                if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) ty = i;
            for (uint32_t i = 0; i < mp.memoryTypeCount && ty == UINT32_MAX; i++)
                if (mr.memoryTypeBits >> i & 1) ty = i;
            VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, ty};
            if (ty == UINT32_MAX || t->real.vkAllocateMemory(t->device, &ai, NULL, &mem) != VK_SUCCESS ||
                t->real.vkBindImageMemory(t->device, im, mem, 0) != VK_SUCCESS) {
                if (mem) t->real.vkFreeMemory(t->device, mem, NULL);
                t->real.vkDestroyImage(t->device, im, NULL);
                im = VK_NULL_HANDLE, mem = VK_NULL_HANDLE;
            }
        } else
            im = VK_NULL_HANDLE;
        if (im) x->stage[x->nstage++] = (fc_stage){0, fmt, w, h, im, mem};
    }
    pthread_mutex_unlock(&x->lk);
    return im;
}

/* the pass's end (rendering ended, not suspended): shots of each attachment + indirect arguments */
static void pass_end_inject(VkCommandBuffer cb)
{
    fc_dev *x = fl.x;
    vkb_dispatch *dt = &fl.t->dt;
    fc_batch b;
    memset(&b, 0, sizeof(b));
    b.kind = 1, b.cap = fl.cap, b.cbseq = fl.seq, b.frame = fl.frame, b.pass = fl.pass, b.cmd = fl.cmd, b.draw = fl.draws;
    b.shot = calloc(FC_ATT, sizeof(fc_shot));
    b.ind = fl.nind ? calloc(fl.nind, sizeof(fc_indr)) : NULL;
    if (!b.shot || (fl.nind && !b.ind) || !x->ring) {
        free(b.shot), free(b.ind);
        fl.nind = 0;
        return;
    }
    /* sizes first */
    uint64_t need = 64;
    for (uint32_t a = 0; a < fl.natt; a++) {
        fc_att *at = &fl.att[a];
        fc_shot *s = &b.shot[b.nshot++];
        memcpy(s->name, at->name, 4);
        s->img = at->img, s->view = at->view, s->fmt = at->fmt, s->w = at->w, s->h = at->h, s->mip = at->mip, s->layer = at->layer;
        pthread_mutex_lock(&glk);
        fc_img *ii = ifind(at->img, 0);
        uint32_t usage = ii ? ii->usage : 0, samples = ii ? ii->samples : 0;
        pthread_mutex_unlock(&glk);
        uint32_t bpt = fmt_info(at->fmt, NULL, NULL);
        if (!at->img || !at->w) snprintf(s->skip, sizeof(s->skip), "unknown image");
        else if (!ii) snprintf(s->skip, sizeof(s->skip), "image not seen");
        else if (!(usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) snprintf(s->skip, sizeof(s->skip), "no transfer-src");
        else if (samples > 1) snprintf(s->skip, sizeof(s->skip), "multisampled");
        else if (!bpt) snprintf(s->skip, sizeof(s->skip), "format %u", at->fmt);
        if (s->skip[0]) continue;
        s->bpt = bpt;
        s->aspect = is_ds(at->fmt) ? (at->fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT) : VK_IMAGE_ASPECT_COLOR_BIT;
        s->sw = at->w < fc_w ? at->w : fc_w;
        s->sh = (uint32_t)(((uint64_t)at->h * s->sw + at->w / 2) / at->w);
        if (!s->sh) s->sh = 1;
        s->mode = blittable(x, at->fmt) ? 1 : 2;
        s->rowbytes = s->mode == 1 ? s->sw * bpt : at->w * bpt;
        s->bytes = (uint64_t)s->rowbytes * s->sh;
        need += (s->bytes + 15) & ~15ull;
    }
    for (uint32_t i = 0; i < fl.nind; i++) {
        fc_pind *p = &fl.ind[i];
        fc_indr *r = &b.ind[b.nind++];
        r->draw = p->draw, r->cmd = p->cmd, r->kind = p->kind, r->has_count = p->cbuf != 0, r->stride = p->stride, r->max = p->max;
        uint32_t rs = p->kind == 2 || p->kind == 4 ? 20 : 16; /* indexed records are 20 bytes */
        if (r->stride < rs) r->stride = rs;
        uint32_t nrec = p->max < fc_rec ? p->max : fc_rec;
        pthread_mutex_lock(&glk);
        fc_buf *bb = bfind(p->buf, 0);
        uint64_t bsz = bb ? bb->size : 0;
        pthread_mutex_unlock(&glk);
        if (!bsz) nrec = 0; /* a buffer not seen made: no read past its end */
        if (bsz && p->off < bsz) {
            uint64_t fit = (bsz - p->off - (r->stride - rs)) / r->stride;
            if (bsz - p->off < rs) fit = 0;
            if (fit < nrec) nrec = (uint32_t)fit;
        }
        r->nrec = nrec;
        need += 16 + (((uint64_t)nrec * r->stride + 15) & ~15ull);
    }
    uint64_t base = rres(x, need);
    if (base == ~0ull) {
        __atomic_add_fetch(&x->budget_skips, 1, __ATOMIC_RELAXED);
        for (uint32_t a = 0; a < b.nshot; a++)
            if (!b.shot[a].skip[0]) snprintf(b.shot[a].skip, sizeof(b.shot[a].skip), "budget");
        for (uint32_t i = 0; i < b.nind; i++) b.ind[i].nrec = 0, b.ind[i].has_count = 0, b.ind[i].coff = b.ind[i].aoff = ~0ull;
        b.off = ~0ull;
        bat_add(x, &b);
        fl.nind = 0;
        return;
    }
    b.off = base;
    uint64_t o = base + 64;
    fl.self = 1;
    bar_mem(dt, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    for (uint32_t a = 0; a < b.nshot; a++) {
        fc_shot *s = &b.shot[a];
        if (s->skip[0]) continue;
        fc_att *at = &fl.att[a];
        uint32_t lay = at->layout;
        if (lay == VK_IMAGE_LAYOUT_UNDEFINED || lay == VK_IMAGE_LAYOUT_PREINITIALIZED) {
            snprintf(s->skip, sizeof(s->skip), "layout %u", lay);
            continue;
        }
        VkImage im = (VkImage)(uintptr_t)s->img;
        uint32_t full = is_ds(s->fmt) ? ds_aspects(s->fmt) : VK_IMAGE_ASPECT_COLOR_BIT;
        int move = lay != VK_IMAGE_LAYOUT_GENERAL && lay != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        uint32_t srcl = move ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : lay;
        if (move) bar_img(dt, cb, im, full, s->mip, s->layer, lay, srcl, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkImage st = s->mode == 1 ? stage_get(x, s->fmt, s->sw, s->sh) : VK_NULL_HANDLE;
        if (s->mode == 1 && !st) { /* no staging image: rows */
            s->mode = 2, s->rowbytes = s->w * s->bpt;
            uint64_t nb = (uint64_t)s->rowbytes * s->sh;
            if (nb > s->bytes) {
                snprintf(s->skip, sizeof(s->skip), "no staging image");
                if (move) bar_img(dt, cb, im, full, s->mip, s->layer, srcl, lay, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
                continue;
            }
            s->bytes = nb;
        }
        s->off = o;
        if (s->mode == 1) {
            bar_img(dt, cb, st, full, 0, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageBlit r = {{s->aspect, s->mip, s->layer, 1}, {{0, 0, 0}, {(int32_t)s->w, (int32_t)s->h, 1}}, {s->aspect, 0, 0, 1},
                             {{0, 0, 0}, {(int32_t)s->sw, (int32_t)s->sh, 1}}};
            dt->vkCmdBlitImage(cb, im, (VkImageLayout)srcl, st, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_NEAREST);
            bar_img(dt, cb, st, full, 0, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy c = {o, 0, 0, {s->aspect, 0, 0, 1}, {0, 0, 0}, {s->sw, s->sh, 1}};
            dt->vkCmdCopyImageToBuffer(cb, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, x->ring, 1, &c);
        } else {
            VkBufferImageCopy *rg = calloc(s->sh, sizeof(*rg));
            if (rg) {
                for (uint32_t r = 0; r < s->sh; r++) {
                    uint32_t y = (uint32_t)(((uint64_t)r * 2 + 1) * s->h / (2 * (uint64_t)s->sh));
                    rg[r] = (VkBufferImageCopy){o + (uint64_t)r * s->rowbytes, 0, 0, {s->aspect, s->mip, s->layer, 1}, {0, (int32_t)y, 0}, {s->w, 1, 1}};
                }
                dt->vkCmdCopyImageToBuffer(cb, im, (VkImageLayout)srcl, x->ring, s->sh, rg);
                free(rg);
            } else
                snprintf(s->skip, sizeof(s->skip), "no memory");
        }
        o += (s->bytes + 15) & ~15ull;
        if (move) bar_img(dt, cb, im, full, s->mip, s->layer, srcl, lay, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        __atomic_add_fetch(&x->shots, 1, __ATOMIC_RELAXED);
    }
    for (uint32_t i = 0; i < b.nind; i++) {
        fc_indr *r = &b.ind[i];
        fc_pind *p = &fl.ind[i];
        r->coff = o, r->aoff = o + 16;
        if (r->has_count) {
            VkBufferCopy c = {p->coff, o, 4};
            dt->vkCmdCopyBuffer(cb, (VkBuffer)(uintptr_t)p->cbuf, x->ring, 1, &c);
        }
        if (r->nrec) {
            VkBufferCopy c = {p->off, o + 16, (VkDeviceSize)r->nrec * r->stride - (r->stride - (r->kind == 2 || r->kind == 4 ? 20 : 16))};
            dt->vkCmdCopyBuffer(cb, (VkBuffer)(uintptr_t)p->buf, x->ring, 1, &c);
        }
        o += 16 + (((uint64_t)r->nrec * r->stride + 15) & ~15ull);
        __atomic_add_fetch(&x->inds, 1, __ATOMIC_RELAXED);
    }
    tag_end(x, dt, cb, &b);
    fl.self = 0;
    bat_add(x, &b);
    fl.nind = 0;
}

/* after a draw inside a dynamic rendering (VKBRIDGE_FCAP_PROBE): the texel under each point of each attachment, then the rendering again */
static void probe_inject(VkCommandBuffer cb)
{
    fc_dev *x = fl.x;
    if (!fl.probing || fl.qactive || fl.probes_done >= fc_probe_max || !x->ring) return;
    vkb_dispatch *dt = &fl.t->dt;
    fc_batch b;
    memset(&b, 0, sizeof(b));
    b.kind = 2, b.cap = fl.cap, b.cbseq = fl.seq, b.frame = fl.frame, b.pass = fl.pass, b.cmd = fl.cmd, b.draw = fl.draws;
    b.probe = calloc(FC_ATT * FC_PTS, sizeof(fc_probe));
    if (!b.probe) return;
    uint64_t base = rres(x, 64 + (uint64_t)FC_ATT * FC_PTS * 16);
    if (base == ~0ull) {
        free(b.probe);
        __atomic_add_fetch(&x->budget_skips, 1, __ATOMIC_RELAXED);
        return;
    }
    b.off = base;
    fl.probes_done++;
    fl.self = 1;
    dt->vkCmdEndRendering(cb);
    bar_mem(dt, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    uint64_t o = base + 64;
    for (uint32_t a = 0; a < fl.natt; a++) {
        fc_att *at = &fl.att[a];
        uint32_t bpt = fmt_info(at->fmt, NULL, NULL);
        pthread_mutex_lock(&glk);
        fc_img *ii = ifind(at->img, 0);
        int ok = ii && (ii->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && ii->samples <= 1;
        pthread_mutex_unlock(&glk);
        uint32_t lay = at->layout;
        if (!ok || !bpt || !at->w || lay == VK_IMAGE_LAYOUT_UNDEFINED) continue;
        VkImage im = (VkImage)(uintptr_t)at->img;
        uint32_t full = is_ds(at->fmt) ? ds_aspects(at->fmt) : VK_IMAGE_ASPECT_COLOR_BIT;
        int move = lay != VK_IMAGE_LAYOUT_GENERAL && lay != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        uint32_t srcl = move ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : lay;
        if (move) bar_img(dt, cb, im, full, at->mip, at->layer, lay, srcl, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy rg[FC_PTS];
        uint32_t n = 0;
        for (uint32_t k = 0; k < fc_npts; k++) {
            fc_probe *p = &b.probe[b.nprobe++];
            memcpy(p->name, at->name, 4);
            p->fmt = at->fmt, p->pt = k, p->bpt = bpt, p->img = at->img;
            p->px = (uint32_t)(fc_pts[k][0] * at->w), p->py = (uint32_t)(fc_pts[k][1] * at->h);
            if (p->px >= at->w) p->px = at->w - 1;
            if (p->py >= at->h) p->py = at->h - 1;
            p->off = o;
            rg[n++] = (VkBufferImageCopy){o, 0, 0, {at->aspect, at->mip, at->layer, 1}, {(int32_t)p->px, (int32_t)p->py, 0}, {1, 1, 1}};
            o += 16;
        }
        dt->vkCmdCopyImageToBuffer(cb, im, (VkImageLayout)srcl, x->ring, n, rg);
        if (move) bar_img(dt, cb, im, full, at->mip, at->layer, srcl, lay, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    }
    tag_end(x, dt, cb, &b);
    bar_mem(dt, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    dt->vkCmdBeginRendering(cb, &fl.ri);
    fl.self = 0;
    __atomic_add_fetch(&x->probes, 1, __ATOMIC_RELAXED);
    bat_add(x, &b);
}

/* dispatch-indirect arguments, at the recording's end */
static void dind_inject(VkCommandBuffer cb)
{
    fc_dev *x = fl.x;
    if (!fl.ndind || !x->ring) return;
    vkb_dispatch *dt = &fl.t->dt;
    fc_batch b;
    memset(&b, 0, sizeof(b));
    b.kind = 3, b.cap = fl.cap, b.cbseq = fl.seq, b.frame = fl.frame, b.cmd = fl.cmd;
    b.ind = calloc(fl.ndind, sizeof(fc_indr));
    uint64_t base = b.ind ? rres(x, 64 + 16ull * fl.ndind) : ~0ull;
    if (base == ~0ull) {
        free(b.ind);
        fl.ndind = 0;
        return;
    }
    b.off = base;
    fl.self = 1;
    bar_mem(dt, cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    for (uint32_t i = 0; i < fl.ndind; i++) {
        fc_indr *r = &b.ind[b.nind++];
        r->draw = fl.dind[i].draw, r->cmd = fl.dind[i].cmd, r->kind = 9, r->aoff = base + 64 + 16ull * i, r->nrec = 1, r->stride = 12;
        VkBufferCopy c = {fl.dind[i].off, r->aoff, 12};
        dt->vkCmdCopyBuffer(cb, (VkBuffer)(uintptr_t)fl.dind[i].buf, x->ring, 1, &c);
    }
    tag_end(x, dt, cb, &b);
    fl.self = 0;
    bat_add(x, &b);
    fl.ndind = 0;
}

/* ---------- descriptor resolution (the chain probe's tables) ---------- */
static int va_cmp(const void *a, const void *b)
{
    const fc_va *x = a, *y = b;
    return x->va < y->va ? -1 : x->va > y->va;
}
static int va_find(uint64_t va, fc_va *out)
{
    int ok = 0;
    pthread_mutex_lock(&glk);
    if (!vas_sorted && nvas) qsort(vas, nvas, sizeof(*vas), va_cmp), vas_sorted = 1;
    uint32_t lo = 0, hi = nvas;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (vas[m].va <= va) lo = m + 1;
        else hi = m;
    }
    if (lo && va < vas[lo - 1].va + vas[lo - 1].size) *out = vas[lo - 1], ok = 1;
    pthread_mutex_unlock(&glk);
    return ok;
}

static void emit_state(int bp, const uint64_t *mods, uint32_t nmods)
{
    ap(",\"sets\":[");
    for (int i = 0; i < 8; i++) ap("%s\"0x%llx\"", i ? "," : "", (unsigned long long)fl.sets[bp][i]);
    ap("]");
    if (fl.ndofs[bp]) {
        ap(",\"dofs\":[");
        for (uint32_t i = 0; i < fl.ndofs[bp]; i++) ap("%s%u", i ? "," : "", fl.dofs[bp][i]);
        ap("]");
    }
    uint32_t words[FC_PC];
    uint8_t widx[FC_PC];
    uint32_t nw = 0;
    ap(",\"pc\":[");
    for (uint32_t i = 0; i < FC_PC; i++)
        if (fl.pcm[bp] >> i & 1) {
            ap("%s[%u,%u]", nw ? "," : "", i, fl.pc[bp][i]);
            words[nw] = fl.pc[bp][i], widx[nw] = (uint8_t)i, nw++;
        }
    ap("]");
    if (fl.npd[bp]) {
        ap(",\"pd\":[");
        for (uint32_t i = 0; i < fl.npd[bp]; i++)
            ap("%s{\"set\":%u,\"b\":%u,\"ty\":%u,\"o\":\"0x%llx\",\"off\":%llu,\"rng\":%llu}", i ? "," : "", fl.pd[bp][i].set, fl.pd[bp][i].bind,
               fl.pd[bp][i].type, (unsigned long long)fl.pd[bp][i].obj, (unsigned long long)fl.pd[bp][i].off, (unsigned long long)fl.pd[bp][i].range);
        ap("]");
    }
    vkb_cprobe_hit h[FC_HITS];
    uint32_t nh = vkb_cprobe_lookup(mods, nmods, fl.sets[bp], words, widx, nw, fc_span, h, FC_HITS);
    ap(",\"res\":[");
    for (uint32_t i = 0; i < nh; i++) {
        const char *st = h[i].absent ? "null" : h[i].kind == 3 ? "noview" : "ok";
        ap("%s{\"w\":%d,\"e\":%u,\"si\":%u,\"b\":%u,\"ty\":%u,\"st\":\"%s\",\"o\":\"0x%llx\"", i ? "," : "", h[i].word == 0xffff ? -1 : (int)h[i].word,
           h[i].elem, h[i].set_idx, h[i].binding, h[i].type, st, (unsigned long long)h[i].obj);
        if (h[i].kind == 1)
            ap(",\"img\":\"0x%llx\",\"fmt\":%u,\"mip\":[%llu,%llu],\"lay\":[%u,%u]", (unsigned long long)h[i].obj2, h[i].fmt, (unsigned long long)h[i].a0,
               (unsigned long long)h[i].a1, h[i].l0, h[i].l1);
        else if (h[i].kind == 2)
            ap(",\"buf\":\"0x%llx\",\"r\":[%llu,%llu]", (unsigned long long)h[i].obj2, (unsigned long long)h[i].a0, (unsigned long long)h[i].a1);
        ap(",\"acc\":%u}", h[i].acc);
    }
    ap("]");
    /* 64-bit push words that fall in a buffer's device address range */
    int first = 1;
    for (uint32_t i = 0; i + 1 < FC_PC; i++) {
        if (!(fl.pcm[bp] >> i & 1) || !(fl.pcm[bp] >> (i + 1) & 1) || !fl.pc[bp][i + 1]) continue;
        uint64_t va = (uint64_t)fl.pc[bp][i + 1] << 32 | fl.pc[bp][i];
        fc_va v;
        if (!va_find(va, &v)) continue;
        ap("%s{\"w\":%u,\"va\":\"0x%llx\",\"buf\":\"0x%llx\",\"off\":%llu,\"size\":%llu}", first ? ",\"va\":[" : ",", i, (unsigned long long)va,
           (unsigned long long)v.buf, (unsigned long long)(va - v.va), (unsigned long long)v.size);
        first = 0;
        i++;
    }
    if (!first) ap("]");
}

static void emit_pipe(uint64_t p, uint64_t *mods, uint32_t *nmods)
{
    fc_pipe e;
    memset(&e, 0, sizeof(e));
    pthread_mutex_lock(&glk);
    fc_pipe *q = pfind(p, 0);
    if (q) e = *q;
    pthread_mutex_unlock(&glk);
    ap(",\"pipe\":\"0x%llx\"", (unsigned long long)p);
    *nmods = 0;
    if (e.cs) ap(",\"cs\":\"h-%016llx\"", (unsigned long long)e.cs), mods[(*nmods)++] = e.cs;
    if (e.vs) ap(",\"vs\":\"h-%016llx\"", (unsigned long long)e.vs), mods[(*nmods)++] = e.vs;
    if (e.fs) ap(",\"fs\":\"h-%016llx\"", (unsigned long long)e.fs), mods[(*nmods)++] = e.fs;
    if (!q) ap(",\"pipe_unknown\":1");
}

static void emit_dyn(void)
{
    if (!fl.dyn_dirty) return;
    fl.dyn_dirty = 0;
    ap(",\"dyn\":{\"vp\":[%.1f,%.1f,%.1f,%.1f,%.3f,%.3f],\"sc\":[%d,%d,%d,%d],\"cull\":%d,\"ff\":%d,\"dt\":%d,\"dw\":%d,\"dc\":%d,\"st\":%d,\"topo\":%d,"
       "\"rd\":%d,\"cwm\":%d}",
       fl.vp[0], fl.vp[1], fl.vp[2], fl.vp[3], fl.vpd[0], fl.vpd[1], fl.sc[0], fl.sc[1], fl.sc[2], fl.sc[3], fl.cull, fl.front, fl.dt, fl.dw, fl.dc, fl.st,
       fl.topo, fl.rd, fl.cwm);
}

static const char *const dk[] = {"draw", "idx", "ind", "idxind", "cnt", "idxcnt"};
/* kind 0 draw, 1 idx, 2 ind, 3 idxind, 4 cnt, 5 idxcnt */
static void on_draw(VkCommandBuffer cb, int kind, const uint32_t *a, uint32_t na, uint64_t buf, uint64_t off, uint64_t cbuf, uint64_t coff, uint32_t max,
                    uint32_t stride)
{
    uint64_t mods[4];
    uint32_t nm;
    ap("{\"t\":\"draw\",\"s\":%u,\"i\":%u,\"p\":%u,\"d\":%u,\"k\":\"%s\",\"a\":[", fl.seq, fl.cmd, fl.pass, fl.draws, dk[kind]);
    for (uint32_t i = 0; i < na; i++) ap("%s%u", i ? "," : "", a[i]);
    ap("]");
    if (!fl.in_pass) ap(",\"outside_pass\":1");
    emit_pipe(vkb_srv_replay_gfx, mods, &nm);
    if (kind == 1 || kind == 3 || kind == 5) ap(",\"ib\":[\"0x%llx\",%llu,%u]", (unsigned long long)fl.ib, (unsigned long long)fl.ibo, fl.ibt);
    ap(",\"vb\":[");
    int any = 0;
    for (int i = 0; i < 8; i++)
        if (fl.vb[i]) ap("%s[%d,\"0x%llx\",%llu]", any ? "," : "", i, (unsigned long long)fl.vb[i], (unsigned long long)fl.vbo[i]), any = 1;
    ap("]");
    if (kind >= 2) {
        ap(",\"ind\":{\"buf\":\"0x%llx\",\"off\":%llu,\"max\":%u,\"stride\":%u", (unsigned long long)buf, (unsigned long long)off, max, stride);
        if (cbuf) ap(",\"cbuf\":\"0x%llx\",\"coff\":%llu", (unsigned long long)cbuf, (unsigned long long)coff);
        ap("}");
        if (fl.nind < FC_IND && fl.in_pass)
            fl.ind[fl.nind++] = (fc_pind){buf, off, cbuf, coff, max, stride, (uint32_t)kind, fl.draws, fl.cmd};
        else
            fl.ind_over++;
    }
    emit_dyn();
    emit_state(0, mods, nm);
    ap("}\n");
    fl.draws++;
    if (fl.in_pass && fl.kind == 1 && fc_npts) probe_inject(cb);
}

/* ---------- command wrappers ---------- */
#define X0 fc_dev *x = cur()
#define LIVE(cb) (live(cb) && fl.x == x)

static VKAPI_ATTR void VKAPI_CALL fc_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n,
                                                           const VkDescriptorSet *s, uint32_t nd, const uint32_t *d)
{
    X0;
    if (!x || !x->n_bds) return;
    x->n_bds(cb, bp, l, first, n, s, nd, d);
    if (!LIVE(cb) || !s || (bp != VK_PIPELINE_BIND_POINT_GRAPHICS && bp != VK_PIPELINE_BIND_POINT_COMPUTE)) return;
    int k = bp == VK_PIPELINE_BIND_POINT_COMPUTE;
    for (uint32_t i = 0; i < n && first + i < 8; i++) fl.sets[k][first + i] = (uint64_t)(uintptr_t)s[i];
    fl.ndofs[k] = nd < 8 ? nd : 8;
    for (uint32_t i = 0; i < fl.ndofs[k]; i++) fl.dofs[k][i] = d[i];
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo *in)
{
    X0;
    if (!x || !x->n_bds2) return;
    x->n_bds2(cb, in);
    if (!LIVE(cb) || !in || !in->pDescriptorSets) return;
    for (int k = 0; k < 2; k++) {
        if (!(in->stageFlags & (k ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS))) continue;
        for (uint32_t i = 0; i < in->descriptorSetCount && in->firstSet + i < 8; i++) fl.sets[k][in->firstSet + i] = (uint64_t)(uintptr_t)in->pDescriptorSets[i];
    }
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size, const void *v)
{
    X0;
    if (!x || !x->n_pc) return;
    x->n_pc(cb, l, st, off, size, v);
    if (!LIVE(cb) || !v) return;
    for (int k = 0; k < 2; k++) {
        if (!(st & (k ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS))) continue;
        for (uint32_t i = off / 4; i < FC_PC && i * 4 + 4 <= off + size; i++) {
            memcpy(&fl.pc[k][i], (const uint8_t *)v + (i * 4 - off), 4);
            fl.pcm[k] |= 1ull << i;
        }
    }
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n,
                                                          const VkWriteDescriptorSet *w)
{
    X0;
    if (!x || !x->n_pd) return;
    x->n_pd(cb, bp, l, set, n, w);
    if (!LIVE(cb) || !w || (bp != VK_PIPELINE_BIND_POINT_GRAPHICS && bp != VK_PIPELINE_BIND_POINT_COMPUTE)) return;
    int k = bp == VK_PIPELINE_BIND_POINT_COMPUTE;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t t = (uint32_t)w[i].descriptorType;
        uint64_t obj = 0, o = 0, r = 0;
        if (t <= 3 || t == 10) obj = w[i].pImageInfo ? (uint64_t)(uintptr_t)w[i].pImageInfo[0].imageView : 0;
        else if (t == 4 || t == 5) obj = w[i].pTexelBufferView ? (uint64_t)(uintptr_t)w[i].pTexelBufferView[0] : 0;
        else if (t >= 6 && t <= 9 && w[i].pBufferInfo) obj = (uint64_t)(uintptr_t)w[i].pBufferInfo[0].buffer, o = w[i].pBufferInfo[0].offset, r = w[i].pBufferInfo[0].range;
        uint32_t j = 0;
        while (j < fl.npd[k] && !(fl.pd[k][j].set == set && fl.pd[k][j].bind == w[i].dstBinding)) j++;
        if (j == fl.npd[k] && j < FC_PD) fl.npd[k]++;
        if (j < FC_PD) fl.pd[k][j].set = set, fl.pd[k][j].bind = w[i].dstBinding, fl.pd[k][j].type = t, fl.pd[k][j].obj = obj, fl.pd[k][j].off = o, fl.pd[k][j].range = r;
    }
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o)
{
    X0;
    if (!x || !x->n_bvb) return;
    x->n_bvb(cb, first, n, b, o);
    if (!LIVE(cb) || !b) return;
    for (uint32_t i = 0; i < n && first + i < 8; i++) fl.vb[first + i] = (uint64_t)(uintptr_t)b[i], fl.vbo[first + i] = o ? o[i] : 0;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *o,
                                                           const VkDeviceSize *sz, const VkDeviceSize *st)
{
    X0;
    if (!x || !x->n_bvb2) return;
    x->n_bvb2(cb, first, n, b, o, sz, st);
    if (!LIVE(cb) || !b) return;
    for (uint32_t i = 0; i < n && first + i < 8; i++) fl.vb[first + i] = (uint64_t)(uintptr_t)b[i], fl.vbo[first + i] = o ? o[i] : 0;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t)
{
    X0;
    if (!x || !x->n_bib) return;
    x->n_bib(cb, b, o, t);
    if (LIVE(cb)) fl.ib = (uint64_t)(uintptr_t)b, fl.ibo = o, fl.ibt = (uint32_t)t;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBindIndexBuffer2(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize sz, VkIndexType t)
{
    X0;
    if (!x || !x->n_bib2) return;
    x->n_bib2(cb, b, o, sz, t);
    if (LIVE(cb)) fl.ib = (uint64_t)(uintptr_t)b, fl.ibo = o, fl.ibt = (uint32_t)t;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDraw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    X0;
    if (!x || !x->n_d) return;
    x->n_d(cb, a, b, c, d);
    if (!LIVE(cb)) return;
    uint32_t v[4] = {a, b, c, d};
    on_draw(cb, 0, v, 4, 0, 0, 0, 0, 0, 0);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDrawIndexed(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e)
{
    X0;
    if (!x || !x->n_di) return;
    x->n_di(cb, a, b, c, d, e);
    if (!LIVE(cb)) return;
    uint32_t v[5] = {a, b, c, (uint32_t)d, e};
    on_draw(cb, 1, v, 5, 0, 0, 0, 0, 0, 0);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    X0;
    if (!x || !x->n_dind) return;
    x->n_dind(cb, b, o, n, s);
    if (LIVE(cb)) on_draw(cb, 2, NULL, 0, (uint64_t)(uintptr_t)b, o, 0, 0, n, s ? s : 16);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s)
{
    X0;
    if (!x || !x->n_diind) return;
    x->n_diind(cb, b, o, n, s);
    if (LIVE(cb)) on_draw(cb, 3, NULL, 0, (uint64_t)(uintptr_t)b, o, 0, 0, n, s ? s : 20);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer c, VkDeviceSize co, uint32_t m, uint32_t s)
{
    X0;
    if (!x || !x->n_dcnt) return;
    x->n_dcnt(cb, b, o, c, co, m, s);
    if (LIVE(cb)) on_draw(cb, 4, NULL, 0, (uint64_t)(uintptr_t)b, o, (uint64_t)(uintptr_t)c, co, m, s ? s : 16);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer c, VkDeviceSize co, uint32_t m,
                                                                 uint32_t s)
{
    X0;
    if (!x || !x->n_dicnt) return;
    x->n_dicnt(cb, b, o, c, co, m, s);
    if (LIVE(cb)) on_draw(cb, 5, NULL, 0, (uint64_t)(uintptr_t)b, o, (uint64_t)(uintptr_t)c, co, m, s ? s : 20);
}
static void on_disp(int ind, uint32_t gx, uint32_t gy, uint32_t gz, uint64_t buf, uint64_t off)
{
    uint64_t mods[4];
    uint32_t nm;
    ap("{\"t\":\"disp\",\"s\":%u,\"i\":%u,\"k\":\"%s\",\"g\":[%u,%u,%u]", fl.seq, fl.cmd, ind ? "ind" : "disp", gx, gy, gz);
    emit_pipe(vkb_srv_replay_comp, mods, &nm);
    if (ind) {
        ap(",\"ind\":{\"buf\":\"0x%llx\",\"off\":%llu}", (unsigned long long)buf, (unsigned long long)off);
        if (fl.ndind < FC_DIND) fl.dind[fl.ndind++] = (fc_pind){buf, off, 0, 0, 1, 12, 9, fl.ndind, fl.cmd};
    }
    emit_state(1, mods, nm);
    ap("}\n");
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDispatch(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c)
{
    X0;
    if (!x || !x->n_disp) return;
    x->n_disp(cb, a, b, c);
    if (LIVE(cb)) on_disp(0, a, b, c, 0, 0);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDispatchBase(VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t a, uint32_t b, uint32_t c)
{
    X0;
    if (!x || !x->n_dispb) return;
    x->n_dispb(cb, bx, by, bz, a, b, c);
    if (LIVE(cb)) on_disp(0, a, b, c, 0, 0);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o)
{
    X0;
    if (!x || !x->n_dispi) return;
    x->n_dispi(cb, b, o);
    if (LIVE(cb)) on_disp(1, 0, 0, 0, (uint64_t)(uintptr_t)b, o);
}

/* a view -> its image, format, size at its mip */
static void att_fill(fc_att *a, uint64_t view, uint32_t layout, uint32_t load, uint32_t store, const char *name)
{
    memset(a, 0, sizeof(*a));
    snprintf(a->name, sizeof(a->name), "%s", name);
    a->view = view, a->layout = layout, a->load = load, a->store = store;
    pthread_mutex_lock(&glk);
    fc_view *v = vfind(view, 0);
    if (v) {
        a->img = v->img, a->fmt = v->fmt, a->mip = v->mip, a->layer = v->layer;
        fc_img *i = ifind(v->img, 0);
        if (i) {
            a->w = i->w >> v->mip, a->h = i->h >> v->mip;
            if (!a->w) a->w = 1;
            if (!a->h) a->h = 1;
        }
    }
    pthread_mutex_unlock(&glk);
    a->aspect = is_ds(a->fmt) ? (a->fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT) : VK_IMAGE_ASPECT_COLOR_BIT;
}
static void emit_att(const fc_att *a, const VkClearValue *cv)
{
    ap("{\"a\":\"%s\",\"view\":\"0x%llx\",\"img\":\"0x%llx\",\"fmt\":%u,\"w\":%u,\"h\":%u,\"mip\":%u,\"layer\":%u,\"lay\":%u,\"load\":%u,\"store\":%u", a->name,
       (unsigned long long)a->view, (unsigned long long)a->img, a->fmt, a->w, a->h, a->mip, a->layer, a->layout, a->load, a->store);
    if (cv && a->load == VK_ATTACHMENT_LOAD_OP_CLEAR) {
        if (is_ds(a->fmt)) ap(",\"clr\":[%g,%u]", cv->depthStencil.depth, cv->depthStencil.stencil);
        else ap(",\"clr\":[%g,%g,%g,%g]", cv->color.float32[0], cv->color.float32[1], cv->color.float32[2], cv->color.float32[3]);
    }
    ap("}");
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo *ri)
{
    X0;
    if (!x || !x->n_bdr) return;
    x->n_bdr(cb, ri);
    if (!LIVE(cb) || !ri) return;
    int resuming = (ri->flags & VK_RENDERING_RESUMING_BIT) && fl.susp;
    fl.susp = (ri->flags & VK_RENDERING_SUSPENDING_BIT) != 0;
    if (resuming) {
        fl.in_pass = 1;
        return;
    }
    fl.in_pass = 1, fl.kind = 1, fl.pass++, fl.draws = 0, fl.nind = 0, fl.natt = 0, fl.qactive = 0;
    ap("{\"t\":\"pass\",\"s\":%u,\"i\":%u,\"p\":%u,\"kind\":\"dr\",\"flags\":%u,\"area\":[%d,%d,%u,%u],\"layers\":%u,\"vm\":%u,\"att\":[", fl.seq, fl.cmd,
       fl.pass, ri->flags, ri->renderArea.offset.x, ri->renderArea.offset.y, ri->renderArea.extent.width, ri->renderArea.extent.height, ri->layerCount,
       ri->viewMask);
    int first = 1;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && i < 8 && ri->pColorAttachments; i++) {
        const VkRenderingAttachmentInfo *c = &ri->pColorAttachments[i];
        if (!c->imageView) continue;
        char nm[4];
        snprintf(nm, sizeof(nm), "c%u", i);
        fc_att *a = &fl.att[fl.natt++];
        att_fill(a, (uint64_t)(uintptr_t)c->imageView, c->imageLayout, c->loadOp, c->storeOp, nm);
        if (!first) ap(",");
        emit_att(a, &c->clearValue), first = 0;
    }
    const VkRenderingAttachmentInfo *d = ri->pDepthAttachment && ri->pDepthAttachment->imageView ? ri->pDepthAttachment
                                         : ri->pStencilAttachment && ri->pStencilAttachment->imageView ? ri->pStencilAttachment : NULL;
    if (d) {
        fc_att *a = &fl.att[fl.natt++];
        att_fill(a, (uint64_t)(uintptr_t)d->imageView, d->imageLayout, d->loadOp, d->storeOp, "d");
        if (!first) ap(",");
        emit_att(a, &d->clearValue);
    }
    ap("]}\n");
    /* the rendering again after a probe: everything LOADed */
    fl.probing = fc_npts && !(ri->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT | VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT)) &&
                 ri->colorAttachmentCount <= 8;
    if (fl.probing) {
        fl.ri = *ri;
        for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) fl.rca[i] = ri->pColorAttachments[i], fl.rca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        fl.ri.pColorAttachments = ri->colorAttachmentCount ? fl.rca : NULL;
        if (ri->pDepthAttachment) fl.rda = *ri->pDepthAttachment, fl.rda.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, fl.ri.pDepthAttachment = &fl.rda;
        if (ri->pStencilAttachment) fl.rsa = *ri->pStencilAttachment, fl.rsa.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, fl.ri.pStencilAttachment = &fl.rsa;
    }
}
static void pass_end(VkCommandBuffer cb)
{
    ap("{\"t\":\"pend\",\"s\":%u,\"i\":%u,\"p\":%u,\"draws\":%u,\"ind_over\":%u}\n", fl.seq, fl.cmd, fl.pass, fl.draws, fl.ind_over);
    fl.ind_over = 0;
    pass_end_inject(cb);
    fl.in_pass = 0, fl.probing = 0, fl.natt = 0;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdEndRendering(VkCommandBuffer cb)
{
    X0;
    if (!x || !x->n_edr) return;
    x->n_edr(cb);
    if (!LIVE(cb) || !fl.in_pass) return;
    if (fl.susp) {
        fl.in_pass = 0; /* the next part (resuming) goes on with this pass */
        return;
    }
    pass_end(cb);
}
static void rp_begin(VkCommandBuffer cb, const VkRenderPassBeginInfo *b)
{
    if (!b) return;
    fl.in_pass = 1, fl.kind = 2, fl.pass++, fl.draws = 0, fl.nind = 0, fl.natt = 0, fl.probing = 0, fl.susp = 0;
    fc_rp r;
    fc_fb f;
    memset(&r, 0, sizeof(r)), memset(&f, 0, sizeof(f));
    pthread_mutex_lock(&glk);
    fc_rp *rp = rpfind((uint64_t)(uintptr_t)b->renderPass, 0);
    fc_fb *fb = fbfind((uint64_t)(uintptr_t)b->framebuffer, 0);
    if (rp) r = *rp;
    if (fb) f = *fb;
    pthread_mutex_unlock(&glk);
    const VkRenderPassAttachmentBeginInfo *ab = NULL;
    for (const VkBaseInStructure *p = b->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) ab = (const VkRenderPassAttachmentBeginInfo *)p;
    ap("{\"t\":\"pass\",\"s\":%u,\"i\":%u,\"p\":%u,\"kind\":\"rp\",\"rp\":\"0x%llx\",\"fb\":\"0x%llx\",\"area\":[%d,%d,%u,%u],%s\"att\":[", fl.seq, fl.cmd,
       fl.pass, (unsigned long long)(uintptr_t)b->renderPass, (unsigned long long)(uintptr_t)b->framebuffer, b->renderArea.offset.x, b->renderArea.offset.y,
       b->renderArea.extent.width, b->renderArea.extent.height, rp ? "" : "\"rp_unknown\":1,");
    for (uint32_t i = 0; i < r.n && i < FC_ATT; i++) {
        uint64_t v = ab && i < ab->attachmentCount ? (uint64_t)(uintptr_t)ab->pAttachments[i] : f.view[i];
        char nm[4];
        snprintf(nm, sizeof(nm), is_ds(r.fmt[i]) ? "d" : "c%u", i);
        fc_att *a = &fl.att[fl.natt++];
        att_fill(a, v, r.fin[i], r.load[i], r.store[i], nm);
        if (!a->fmt) a->fmt = r.fmt[i];
        if (i) ap(",");
        emit_att(a, b->pClearValues && i < b->clearValueCount ? &b->pClearValues[i] : NULL);
    }
    ap("]}\n");
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *b, VkSubpassContents c)
{
    X0;
    if (!x || !x->n_brp) return;
    x->n_brp(cb, b, c);
    if (LIVE(cb)) rp_begin(cb, b);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo *b, const VkSubpassBeginInfo *s)
{
    X0;
    if (!x || !x->n_brp2) return;
    x->n_brp2(cb, b, s);
    if (LIVE(cb)) rp_begin(cb, b);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdEndRenderPass(VkCommandBuffer cb)
{
    X0;
    if (!x || !x->n_erp) return;
    x->n_erp(cb);
    if (LIVE(cb) && fl.in_pass) pass_end(cb);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdEndRenderPass2(VkCommandBuffer cb, const VkSubpassEndInfo *s)
{
    X0;
    if (!x || !x->n_erp2) return;
    x->n_erp2(cb, s);
    if (LIVE(cb) && fl.in_pass) pass_end(cb);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBeginQuery(VkCommandBuffer cb, VkQueryPool q, uint32_t i, VkQueryControlFlags f)
{
    X0;
    if (!x || !x->n_bq) return;
    x->n_bq(cb, q, i, f);
    if (LIVE(cb) && fl.in_pass) fl.qactive++;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdEndQuery(VkCommandBuffer cb, VkQueryPool q, uint32_t i)
{
    X0;
    if (!x || !x->n_eq) return;
    x->n_eq(cb, q, i);
    if (LIVE(cb) && fl.qactive) fl.qactive--;
}

/* transfers: destination ranges */
static VKAPI_ATTR void VKAPI_CALL fc_CmdCopyBuffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r)
{
    X0;
    if (!x || !x->n_cpb) return;
    x->n_cpb(cb, s, d, n, r);
    if (!LIVE(cb)) return;
    ap("{\"t\":\"x\",\"s\":%u,\"i\":%u,\"n\":\"copybuf\",\"src\":\"0x%llx\",\"dst\":\"0x%llx\",\"r\":[", fl.seq, fl.cmd, (unsigned long long)(uintptr_t)s,
       (unsigned long long)(uintptr_t)d);
    for (uint32_t i = 0; i < n && i < 64; i++) ap("%s[%llu,%llu,%llu]", i ? "," : "", (unsigned long long)r[i].srcOffset, (unsigned long long)r[i].dstOffset, (unsigned long long)r[i].size);
    ap("],\"nr\":%u}\n", n);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdCopyBuffer2(VkCommandBuffer cb, const VkCopyBufferInfo2 *c)
{
    X0;
    if (!x || !x->n_cpb2) return;
    x->n_cpb2(cb, c);
    if (!LIVE(cb) || !c) return;
    ap("{\"t\":\"x\",\"s\":%u,\"i\":%u,\"n\":\"copybuf\",\"src\":\"0x%llx\",\"dst\":\"0x%llx\",\"r\":[", fl.seq, fl.cmd, (unsigned long long)(uintptr_t)c->srcBuffer,
       (unsigned long long)(uintptr_t)c->dstBuffer);
    for (uint32_t i = 0; i < c->regionCount && i < 64; i++)
        ap("%s[%llu,%llu,%llu]", i ? "," : "", (unsigned long long)c->pRegions[i].srcOffset, (unsigned long long)c->pRegions[i].dstOffset,
           (unsigned long long)c->pRegions[i].size);
    ap("],\"nr\":%u}\n", c->regionCount);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdFillBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize s, uint32_t v)
{
    X0;
    if (!x || !x->n_fill) return;
    x->n_fill(cb, b, o, s, v);
    if (LIVE(cb))
        ap("{\"t\":\"x\",\"s\":%u,\"i\":%u,\"n\":\"fill\",\"dst\":\"0x%llx\",\"r\":[[0,%llu,%llu]],\"v\":%u}\n", fl.seq, fl.cmd, (unsigned long long)(uintptr_t)b,
           (unsigned long long)o, (unsigned long long)s, v);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdUpdateBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize s, const void *d)
{
    X0;
    if (!x || !x->n_upd) return;
    x->n_upd(cb, b, o, s, d);
    if (!LIVE(cb)) return;
    ap("{\"t\":\"x\",\"s\":%u,\"i\":%u,\"n\":\"update\",\"dst\":\"0x%llx\",\"r\":[[0,%llu,%llu]],\"w\":[", fl.seq, fl.cmd, (unsigned long long)(uintptr_t)b,
       (unsigned long long)o, (unsigned long long)s);
    for (uint32_t i = 0; d && i < s / 4 && i < 16; i++) ap("%s%u", i ? "," : "", ((const uint32_t *)d)[i]);
    ap("]}\n");
}
static void img_x(const char *n, uint64_t src, uint64_t dst, uint32_t nr)
{
    ap("{\"t\":\"x\",\"s\":%u,\"i\":%u,\"n\":\"%s\",\"src\":\"0x%llx\",\"dst\":\"0x%llx\",\"nr\":%u}\n", fl.seq, fl.cmd, n, (unsigned long long)src,
       (unsigned long long)dst, nr);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r)
{
    X0;
    if (!x || !x->n_cbi) return;
    x->n_cbi(cb, b, i, l, n, r);
    if (LIVE(cb)) img_x("buf2img", (uint64_t)(uintptr_t)b, (uint64_t)(uintptr_t)i, n);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdCopyBufferToImage2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *c)
{
    X0;
    if (!x || !x->n_cbi2) return;
    x->n_cbi2(cb, c);
    if (LIVE(cb) && c) img_x("buf2img", (uint64_t)(uintptr_t)c->srcBuffer, (uint64_t)(uintptr_t)c->dstImage, c->regionCount);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdCopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r)
{
    X0;
    if (!x || !x->n_cpi) return;
    x->n_cpi(cb, s, sl, d, dl, n, r);
    if (LIVE(cb)) img_x("copyimg", (uint64_t)(uintptr_t)s, (uint64_t)(uintptr_t)d, n);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdCopyImage2(VkCommandBuffer cb, const VkCopyImageInfo2 *c)
{
    X0;
    if (!x || !x->n_cpi2) return;
    x->n_cpi2(cb, c);
    if (LIVE(cb) && c) img_x("copyimg", (uint64_t)(uintptr_t)c->srcImage, (uint64_t)(uintptr_t)c->dstImage, c->regionCount);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r,
                                                  VkFilter f)
{
    X0;
    if (!x || !x->n_blit) return;
    x->n_blit(cb, s, sl, d, dl, n, r, f);
    if (LIVE(cb)) img_x("blit", (uint64_t)(uintptr_t)s, (uint64_t)(uintptr_t)d, n);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdBlitImage2(VkCommandBuffer cb, const VkBlitImageInfo2 *c)
{
    X0;
    if (!x || !x->n_blit2) return;
    x->n_blit2(cb, c);
    if (LIVE(cb) && c) img_x("blit", (uint64_t)(uintptr_t)c->srcImage, (uint64_t)(uintptr_t)c->dstImage, c->regionCount);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue *c, uint32_t n,
                                                        const VkImageSubresourceRange *r)
{
    X0;
    if (!x || !x->n_clc) return;
    x->n_clc(cb, i, l, c, n, r);
    if (LIVE(cb))
        ap("{\"t\":\"x\",\"s\":%u,\"i\":%u,\"n\":\"clearcolor\",\"dst\":\"0x%llx\",\"v\":[%g,%g,%g,%g],\"nr\":%u}\n", fl.seq, fl.cmd, (unsigned long long)(uintptr_t)i,
           c ? c->float32[0] : 0, c ? c->float32[1] : 0, c ? c->float32[2] : 0, c ? c->float32[3] : 0, n);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdClearDepthStencilImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *c, uint32_t n,
                                                               const VkImageSubresourceRange *r)
{
    X0;
    if (!x || !x->n_clds) return;
    x->n_clds(cb, i, l, c, n, r);
    if (LIVE(cb))
        ap("{\"t\":\"x\",\"s\":%u,\"i\":%u,\"n\":\"cleards\",\"dst\":\"0x%llx\",\"v\":[%g,%u],\"nr\":%u}\n", fl.seq, fl.cmd, (unsigned long long)(uintptr_t)i,
           c ? c->depth : 0, c ? c->stencil : 0, n);
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdClearAttachments(VkCommandBuffer cb, uint32_t n, const VkClearAttachment *a, uint32_t nr, const VkClearRect *r)
{
    X0;
    if (!x || !x->n_cla) return;
    x->n_cla(cb, n, a, nr, r);
    if (!LIVE(cb)) return;
    ap("{\"t\":\"x\",\"s\":%u,\"i\":%u,\"p\":%u,\"n\":\"clearatt\",\"a\":[", fl.seq, fl.cmd, fl.pass);
    for (uint32_t i = 0; i < n && a; i++) ap("%s[%u,%u]", i ? "," : "", a[i].aspectMask, a[i].colorAttachment);
    ap("],\"rects\":[");
    for (uint32_t i = 0; i < nr && i < 8 && r; i++)
        ap("%s[%d,%d,%u,%u]", i ? "," : "", r[i].rect.offset.x, r[i].rect.offset.y, r[i].rect.extent.width, r[i].rect.extent.height);
    ap("]}\n");
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags df, uint32_t nm,
                                                        const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                                                        const VkImageMemoryBarrier *im)
{
    X0;
    if (!x || !x->n_pb) return;
    x->n_pb(cb, ss, ds, df, nm, m, nb, b, ni, im);
    if (!LIVE(cb)) return;
    ap("{\"t\":\"bar\",\"s\":%u,\"i\":%u,\"ss\":%u,\"ds\":%u,\"mem\":%u,\"img\":[", fl.seq, fl.cmd, ss, ds, nm);
    for (uint32_t i = 0; i < ni && i < 32 && im; i++)
        ap("%s[\"0x%llx\",%u,%u,%u,%u]", i ? "," : "", (unsigned long long)(uintptr_t)im[i].image, im[i].oldLayout, im[i].newLayout,
           im[i].subresourceRange.baseMipLevel, im[i].subresourceRange.baseArrayLayer);
    ap("],\"buf\":[");
    for (uint32_t i = 0; i < nb && i < 32 && b; i++)
        ap("%s[\"0x%llx\",%llu,%llu]", i ? "," : "", (unsigned long long)(uintptr_t)b[i].buffer, (unsigned long long)b[i].offset, (unsigned long long)b[i].size);
    ap("]}\n");
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo *d)
{
    X0;
    if (!x || !x->n_pb2) return;
    x->n_pb2(cb, d);
    if (!LIVE(cb) || !d) return;
    ap("{\"t\":\"bar\",\"s\":%u,\"i\":%u,\"v\":2,\"mem\":%u,\"img\":[", fl.seq, fl.cmd, d->memoryBarrierCount);
    for (uint32_t i = 0; i < d->imageMemoryBarrierCount && i < 32 && d->pImageMemoryBarriers; i++) {
        const VkImageMemoryBarrier2 *b = &d->pImageMemoryBarriers[i];
        ap("%s[\"0x%llx\",%u,%u,%u,%u]", i ? "," : "", (unsigned long long)(uintptr_t)b->image, b->oldLayout, b->newLayout, b->subresourceRange.baseMipLevel,
           b->subresourceRange.baseArrayLayer);
    }
    ap("],\"buf\":[");
    for (uint32_t i = 0; i < d->bufferMemoryBarrierCount && i < 32 && d->pBufferMemoryBarriers; i++)
        ap("%s[\"0x%llx\",%llu,%llu]", i ? "," : "", (unsigned long long)(uintptr_t)d->pBufferMemoryBarriers[i].buffer,
           (unsigned long long)d->pBufferMemoryBarriers[i].offset, (unsigned long long)d->pBufferMemoryBarriers[i].size);
    ap("]}\n");
}
/* dynamic state */
#define DYN1(fn, slot, T, field)                                       \
    static VKAPI_ATTR void VKAPI_CALL fn(VkCommandBuffer cb, T v)      \
    {                                                                  \
        X0;                                                            \
        if (!x || !x->slot) return;                                    \
        x->slot(cb, v);                                                \
        if (LIVE(cb)) fl.field = (int32_t)v, fl.dyn_dirty = 1;         \
    }
DYN1(fc_CmdSetCullMode, n_scull, VkCullModeFlags, cull)
DYN1(fc_CmdSetFrontFace, n_sff, VkFrontFace, front)
DYN1(fc_CmdSetDepthTestEnable, n_sdt, VkBool32, dt)
DYN1(fc_CmdSetDepthWriteEnable, n_sdw, VkBool32, dw)
DYN1(fc_CmdSetDepthCompareOp, n_sdc, VkCompareOp, dc)
DYN1(fc_CmdSetStencilTestEnable, n_sst, VkBool32, st)
DYN1(fc_CmdSetPrimitiveTopology, n_stopo, VkPrimitiveTopology, topo)
DYN1(fc_CmdSetRasterizerDiscardEnable, n_srd, VkBool32, rd)
static VKAPI_ATTR void VKAPI_CALL fc_CmdSetViewport(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkViewport *v)
{
    X0;
    if (!x || !x->n_svp) return;
    x->n_svp(cb, f, n, v);
    if (LIVE(cb) && v && n && !f)
        fl.vp[0] = v->x, fl.vp[1] = v->y, fl.vp[2] = v->width, fl.vp[3] = v->height, fl.vpd[0] = v->minDepth, fl.vpd[1] = v->maxDepth, fl.dyn_dirty = 1;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdSetViewportWithCount(VkCommandBuffer cb, uint32_t n, const VkViewport *v)
{
    X0;
    if (!x || !x->n_svpc) return;
    x->n_svpc(cb, n, v);
    if (LIVE(cb) && v && n)
        fl.vp[0] = v->x, fl.vp[1] = v->y, fl.vp[2] = v->width, fl.vp[3] = v->height, fl.vpd[0] = v->minDepth, fl.vpd[1] = v->maxDepth, fl.dyn_dirty = 1;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdSetScissor(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkRect2D *r)
{
    X0;
    if (!x || !x->n_ssc) return;
    x->n_ssc(cb, f, n, r);
    if (LIVE(cb) && r && n && !f) fl.sc[0] = r->offset.x, fl.sc[1] = r->offset.y, fl.sc[2] = (int32_t)r->extent.width, fl.sc[3] = (int32_t)r->extent.height, fl.dyn_dirty = 1;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdSetScissorWithCount(VkCommandBuffer cb, uint32_t n, const VkRect2D *r)
{
    X0;
    if (!x || !x->n_sscc) return;
    x->n_sscc(cb, n, r);
    if (LIVE(cb) && r && n) fl.sc[0] = r->offset.x, fl.sc[1] = r->offset.y, fl.sc[2] = (int32_t)r->extent.width, fl.sc[3] = (int32_t)r->extent.height, fl.dyn_dirty = 1;
}
static VKAPI_ATTR void VKAPI_CALL fc_CmdSetColorWriteMaskEXT(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkColorComponentFlags *m)
{
    X0;
    if (!x || !x->n_scwm) return;
    x->n_scwm(cb, f, n, m);
    if (LIVE(cb) && m && n && !f) fl.cwm = (int32_t)m[0], fl.dyn_dirty = 1;
}

/* ---------- object creates (low level: driver-side images, views, buffers) ---------- */
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->n_ci) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->n_ci(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        pthread_mutex_lock(&glk);
        fc_img *e = ifind((uint64_t)(uintptr_t)*out, 1);
        if (e)
            e->fmt = ci->format, e->w = ci->extent.width, e->h = ci->extent.height, e->d = ci->extent.depth, e->mips = ci->mipLevels,
            e->layers = ci->arrayLayers, e->samples = ci->samples, e->usage = ci->usage, e->type = ci->imageType;
        pthread_mutex_unlock(&glk);
    }
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->n_civ) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->n_civ(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        pthread_mutex_lock(&glk);
        fc_view *e = vfind((uint64_t)(uintptr_t)*out, 1);
        if (e)
            e->img = (uint64_t)(uintptr_t)ci->image, e->fmt = ci->format, e->mip = ci->subresourceRange.baseMipLevel,
            e->layer = ci->subresourceRange.baseArrayLayer, e->nlayers = ci->subresourceRange.layerCount;
        pthread_mutex_unlock(&glk);
    }
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->n_cb) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->n_cb(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        pthread_mutex_lock(&glk);
        fc_buf *e = bfind((uint64_t)(uintptr_t)*out, 1);
        if (e) e->size = ci->size, e->usage = ci->usage, e->va = 0;
        pthread_mutex_unlock(&glk);
    }
    return r;
}
static VKAPI_ATTR VkDeviceAddress VKAPI_CALL fc_GetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo *i)
{
    fc_dev *x = devof(d);
    if (!x || !x->n_bda) return 0;
    VkDeviceAddress va = x->n_bda(d, i);
    if (va && i) {
        pthread_mutex_lock(&glk);
        fc_buf *e = bfind((uint64_t)(uintptr_t)i->buffer, 0);
        if (e && e->va != va) {
            e->va = va;
            if (nvas == cvas) {
                uint32_t nc = cvas ? cvas * 2 : 4096;
                fc_va *nv = realloc(vas, nc * sizeof(*vas));
                if (nv) vas = nv, cvas = nc;
            }
            if (nvas < cvas) vas[nvas++] = (fc_va){va, e->size, (uint64_t)(uintptr_t)i->buffer}, vas_sorted = 0;
        }
        pthread_mutex_unlock(&glk);
    }
    return va;
}
static void rp_note(uint64_t h, uint32_t n, const uint32_t *fmt, const uint32_t *fin, const uint32_t *ld, const uint32_t *stv)
{
    pthread_mutex_lock(&glk);
    fc_rp *e = rpfind(h, 1);
    if (e) {
        e->n = n < FC_ATT ? n : FC_ATT;
        for (uint32_t i = 0; i < e->n; i++) e->fmt[i] = fmt[i], e->fin[i] = fin[i], e->load[i] = ld[i], e->store[i] = stv[i];
    }
    pthread_mutex_unlock(&glk);
}
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a, VkRenderPass *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->n_crp) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->n_crp(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        uint32_t f[FC_ATT], fi[FC_ATT], l[FC_ATT], s[FC_ATT], n = ci->attachmentCount < FC_ATT ? ci->attachmentCount : FC_ATT;
        for (uint32_t i = 0; i < n; i++) f[i] = ci->pAttachments[i].format, fi[i] = ci->pAttachments[i].finalLayout, l[i] = ci->pAttachments[i].loadOp, s[i] = ci->pAttachments[i].storeOp;
        rp_note((uint64_t)(uintptr_t)*out, n, f, fi, l, s);
    }
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *a, VkRenderPass *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->n_crp2) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->n_crp2(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        uint32_t f[FC_ATT], fi[FC_ATT], l[FC_ATT], s[FC_ATT], n = ci->attachmentCount < FC_ATT ? ci->attachmentCount : FC_ATT;
        for (uint32_t i = 0; i < n; i++) f[i] = ci->pAttachments[i].format, fi[i] = ci->pAttachments[i].finalLayout, l[i] = ci->pAttachments[i].loadOp, s[i] = ci->pAttachments[i].storeOp;
        rp_note((uint64_t)(uintptr_t)*out, n, f, fi, l, s);
    }
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo *ci, const VkAllocationCallbacks *a, VkFramebuffer *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->n_cfb) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->n_cfb(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci) {
        pthread_mutex_lock(&glk);
        fc_fb *e = fbfind((uint64_t)(uintptr_t)*out, 1);
        if (e) {
            e->n = ci->attachmentCount < FC_ATT ? ci->attachmentCount : FC_ATT, e->w = ci->width, e->hgt = ci->height;
            for (uint32_t i = 0; i < e->n; i++) e->view[i] = (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) || !ci->pAttachments ? 0 : (uint64_t)(uintptr_t)ci->pAttachments[i];
        }
        pthread_mutex_unlock(&glk);
    }
    return r;
}

/* ---------- outermost: modules and pipelines as the client made them ---------- */
static uint64_t stage_hash(const VkPipelineShaderStageCreateInfo *s)
{
    if (s->module) {
        pthread_mutex_lock(&glk);
        fc_mod *m = mfind((uint64_t)(uintptr_t)s->module, 0);
        uint64_t h = m ? m->h : 0;
        pthread_mutex_unlock(&glk);
        return h;
    }
    for (const VkBaseInStructure *p = s->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) {
            const VkShaderModuleCreateInfo *m = (const VkShaderModuleCreateInfo *)p;
            if (m->pCode && m->codeSize) {
                uint64_t h = vkb_spv_app_hash(m->pCode, m->codeSize);
                vkb_cprobe_module(h, 0, m->pCode, m->codeSize);
                return h;
            }
        }
    return 0;
}
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->o_csm) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->o_csm(d, ci, a, out);
    if (r == VK_SUCCESS && out && *out && ci && ci->pCode && ci->codeSize) {
        uint64_t h = vkb_spv_app_hash(ci->pCode, ci->codeSize);
        vkb_cprobe_module(h, 0, ci->pCode, ci->codeSize);
        pthread_mutex_lock(&glk);
        fc_mod *m = mfind((uint64_t)(uintptr_t)*out, 1);
        if (m) m->h = h;
        pthread_mutex_unlock(&glk);
    }
    return r;
}
static uint32_t dyn_bit(uint32_t s)
{
    if (s <= 8) return 1u << (16 + s);
    if (s >= 1000267000u && s <= 1000267011u) return 1u << (s - 1000267000u);
    if (s == VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT) return 1u << 30;
    return 0;
}
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                                                 const VkAllocationCallbacks *a, VkPipeline *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->o_cgp) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->o_cgp(d, c, n, ci, a, out);
    if (r < 0 || !out || !ci) return r;
    for (uint32_t i = 0; i < n; i++) {
        if (!out[i]) continue;
        fc_pipe e;
        memset(&e, 0, sizeof(e));
        e.kind = 1, e.lib = (ci[i].flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) != 0;
        for (const VkBaseInStructure *p = ci[i].pNext; p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
                const VkPipelineLibraryCreateInfoKHR *l = (const VkPipelineLibraryCreateInfoKHR *)p;
                pthread_mutex_lock(&glk);
                for (uint32_t k = 0; k < l->libraryCount && l->pLibraries; k++) {
                    fc_pipe *q = pfind((uint64_t)(uintptr_t)l->pLibraries[k], 0);
                    if (!q) continue;
                    if (q->vs) e.vs = q->vs;
                    if (q->fs) e.fs = q->fs;
                    if (q->gs) e.gs = q->gs;
                    if (q->nstride) memcpy(e.stride, q->stride, sizeof(e.stride)), e.nstride = q->nstride;
                    if (q->nblend) memcpy(e.cwm, q->cwm, 8), memcpy(e.blend, q->blend, 8), e.nblend = q->nblend;
                    if (q->dtest | q->dwrite | q->dcmp) e.dtest = q->dtest, e.dwrite = q->dwrite, e.dcmp = q->dcmp;
                    if (q->cull | q->front) e.cull = q->cull, e.front = q->front;
                    e.dyn |= q->dyn;
                }
                pthread_mutex_unlock(&glk);
            }
        for (uint32_t k = 0; k < ci[i].stageCount && ci[i].pStages; k++) {
            uint64_t h = stage_hash(&ci[i].pStages[k]);
            uint32_t st = ci[i].pStages[k].stage;
            if (st == VK_SHADER_STAGE_VERTEX_BIT) e.vs = h;
            else if (st == VK_SHADER_STAGE_FRAGMENT_BIT) e.fs = h;
            else e.gs = h;
        }
        if (ci[i].pInputAssemblyState) e.topo = (uint8_t)ci[i].pInputAssemblyState->topology;
        if (ci[i].pRasterizationState)
            e.cull = (uint8_t)ci[i].pRasterizationState->cullMode, e.front = (uint8_t)ci[i].pRasterizationState->frontFace,
            e.rdisc = (uint8_t)ci[i].pRasterizationState->rasterizerDiscardEnable;
        if (ci[i].pDepthStencilState)
            e.dtest = (uint8_t)ci[i].pDepthStencilState->depthTestEnable, e.dwrite = (uint8_t)ci[i].pDepthStencilState->depthWriteEnable,
            e.dcmp = (uint8_t)ci[i].pDepthStencilState->depthCompareOp, e.stest = (uint8_t)ci[i].pDepthStencilState->stencilTestEnable;
        if (ci[i].pColorBlendState && ci[i].pColorBlendState->pAttachments) {
            e.nblend = (uint8_t)(ci[i].pColorBlendState->attachmentCount < 8 ? ci[i].pColorBlendState->attachmentCount : 8);
            for (uint32_t k = 0; k < e.nblend; k++)
                e.cwm[k] = (uint8_t)ci[i].pColorBlendState->pAttachments[k].colorWriteMask, e.blend[k] = (uint8_t)ci[i].pColorBlendState->pAttachments[k].blendEnable;
        }
        if (ci[i].pVertexInputState && ci[i].pVertexInputState->pVertexBindingDescriptions)
            for (uint32_t k = 0; k < ci[i].pVertexInputState->vertexBindingDescriptionCount; k++) {
                uint32_t bnd = ci[i].pVertexInputState->pVertexBindingDescriptions[k].binding;
                if (bnd < 8) e.stride[bnd] = ci[i].pVertexInputState->pVertexBindingDescriptions[k].stride, e.nstride = e.nstride > bnd + 1 ? e.nstride : bnd + 1;
            }
        if (ci[i].pDynamicState && ci[i].pDynamicState->pDynamicStates)
            for (uint32_t k = 0; k < ci[i].pDynamicState->dynamicStateCount; k++) e.dyn |= dyn_bit(ci[i].pDynamicState->pDynamicStates[k]);
        pthread_mutex_lock(&glk);
        fc_pipe *q = pfind((uint64_t)(uintptr_t)out[i], 1);
        if (q) e.pipe = q->pipe, *q = e;
        pthread_mutex_unlock(&glk);
    }
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL fc_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                                                const VkAllocationCallbacks *a, VkPipeline *out)
{
    fc_dev *x = devof(d);
    if (!x || !x->o_ccp) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = x->o_ccp(d, c, n, ci, a, out);
    if (r < 0 || !out || !ci) return r;
    for (uint32_t i = 0; i < n; i++) {
        if (!out[i]) continue;
        uint64_t h = stage_hash(&ci[i].stage);
        pthread_mutex_lock(&glk);
        fc_pipe *q = pfind((uint64_t)(uintptr_t)out[i], 1);
        if (q) {
            uint64_t p = q->pipe;
            memset(q, 0, sizeof(*q));
            q->pipe = p, q->kind = 2, q->cs = h;
        }
        pthread_mutex_unlock(&glk);
    }
    return r;
}

/* ---------- the replay's hooks (server_conn.c) ---------- */
static uint8_t handled[VKB_CMD_COUNT];
static void handled_init(void)
{
    static const char *const names[] = {"vkCmdBindDescriptorSets", "vkCmdBindDescriptorSets2", "vkCmdPushConstants", "vkCmdPushDescriptorSet",
                                        "vkCmdPushDescriptorSetKHR", "vkCmdBindVertexBuffers", "vkCmdBindVertexBuffers2", "vkCmdBindIndexBuffer",
                                        "vkCmdBindIndexBuffer2", "vkCmdDraw", "vkCmdDrawIndexed", "vkCmdDrawIndirect", "vkCmdDrawIndexedIndirect",
                                        "vkCmdDrawIndirectCount", "vkCmdDrawIndexedIndirectCount", "vkCmdDrawIndirectCountKHR",
                                        "vkCmdDrawIndexedIndirectCountKHR", "vkCmdDispatch", "vkCmdDispatchBase", "vkCmdDispatchIndirect",
                                        "vkCmdBeginRendering", "vkCmdEndRendering", "vkCmdBeginRenderingKHR", "vkCmdEndRenderingKHR",
                                        "vkCmdBeginRenderPass", "vkCmdBeginRenderPass2", "vkCmdEndRenderPass", "vkCmdEndRenderPass2",
                                        "vkCmdCopyBuffer", "vkCmdCopyBuffer2", "vkCmdFillBuffer", "vkCmdUpdateBuffer", "vkCmdCopyBufferToImage",
                                        "vkCmdCopyBufferToImage2", "vkCmdCopyImage", "vkCmdCopyImage2", "vkCmdBlitImage", "vkCmdBlitImage2",
                                        "vkCmdClearColorImage", "vkCmdClearDepthStencilImage", "vkCmdClearAttachments", "vkCmdPipelineBarrier",
                                        "vkCmdPipelineBarrier2", "vkCmdSetViewport", "vkCmdSetScissor", "vkCmdSetViewportWithCount",
                                        "vkCmdSetScissorWithCount", "vkCmdSetCullMode", "vkCmdSetFrontFace", "vkCmdSetDepthTestEnable",
                                        "vkCmdSetDepthWriteEnable", "vkCmdSetDepthCompareOp", "vkCmdSetStencilTestEnable", "vkCmdSetPrimitiveTopology",
                                        "vkCmdSetRasterizerDiscardEnable", "vkCmdSetColorWriteMaskEXT", "vkCmdBindPipeline"};
    for (uint32_t id = 0; id < VKB_CMD_COUNT; id++)
        for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++)
            if (vkb_cmd_names[id] && !strcmp(vkb_cmd_names[id], names[k])) handled[id] = 1;
}

void vkb_fcap_cb_begin(vkb_srv_table *t, VkCommandBuffer cb)
{
    fl.on = 0;
    fc_dev *x = t && t->id < VKB_MAX_TABLES ? fdevs[t->id] : NULL;
    if (!x || !x->on) return;
    int st = __atomic_load_n(&x->state, __ATOMIC_ACQUIRE);
    if (st == 0 && now_ns() - __atomic_load_n(&x->last_look_ns, __ATOMIC_RELAXED) < 250000000ull) return;
    if (st == 2) return;
    pthread_mutex_lock(&x->lk);
    look(x);
    if (x->state != 1) {
        pthread_mutex_unlock(&x->lk);
        return;
    }
    uint32_t seq = ++x->cbseq, frame = x->frame;
    x->active++;
    pthread_mutex_unlock(&x->lk);
    memset(fl.sets, 0, sizeof(fl.sets)), memset(fl.pcm, 0, sizeof(fl.pcm)), memset(fl.npd, 0, sizeof(fl.npd)), memset(fl.ndofs, 0, sizeof(fl.ndofs));
    memset(fl.vb, 0, sizeof(fl.vb)), fl.ib = 0;
    memset(fl.vp, 0, sizeof(fl.vp)), memset(fl.sc, 0, sizeof(fl.sc));
    fl.cull = fl.front = fl.dt = fl.dw = fl.dc = fl.st = fl.topo = fl.rd = fl.cwm = -1, fl.dyn_dirty = 0;
    fl.in_pass = fl.susp = fl.probing = 0, fl.qactive = 0, fl.pass = 0, fl.draws = 0, fl.nind = fl.ndind = 0, fl.ind_over = 0, fl.probes_done = 0;
    fl.on = 1, fl.x = x, fl.t = t, fl.cb = cb, fl.cap = x->cap, fl.seq = seq, fl.frame = frame, fl.cmd = 0, fl.self = 0, fl.n = 0;
    ap("{\"t\":\"cb\",\"s\":%u,\"f\":%u,\"cb\":\"0x%llx\",\"tid\":%d,\"ns\":%llu}\n", seq, frame, (unsigned long long)(uintptr_t)cb, (int)gettid(),
       (unsigned long long)now_ns());
}

void vkb_fcap_cmd(uint32_t id, uint32_t idx)
{
    if (!fl.on) return;
    fl.cmd = idx;
    if (id < VKB_CMD_COUNT && !handled[id]) ap("{\"t\":\"c\",\"s\":%u,\"i\":%u,\"n\":\"%s\"}\n", fl.seq, idx, vkb_cmd_names[id] ? vkb_cmd_names[id] : "?");
}

void vkb_fcap_cb_end(vkb_srv_table *t, VkCommandBuffer cb, int in_pass, uint32_t ncmds)
{
    (void)t;
    if (!fl.on || cb != fl.cb) return;
    if (!in_pass) dind_inject(cb);
    ap("{\"t\":\"cbend\",\"s\":%u,\"cmds\":%u,\"passes\":%u,\"open_pass\":%d}\n", fl.seq, ncmds, fl.pass, in_pass);
    fc_dev *x = fl.x;
    pthread_mutex_lock(&x->lk);
    ev_write_locked(x, fl.b, fl.n);
    if (x->active) x->active--;
    pthread_mutex_unlock(&x->lk);
    if (fl.c > (8u << 20)) free(fl.b), fl.b = NULL, fl.c = 0;
    fl.n = 0, fl.on = 0;
}

void vkb_fcap_submit(vkb_srv_table *t, VkQueue q, uint32_t n, const VkCommandBuffer *cbs)
{
    fc_dev *x = t && t->id < VKB_MAX_TABLES ? fdevs[t->id] : NULL;
    if (!x || !x->on) return;
    int st = __atomic_load_n(&x->state, __ATOMIC_ACQUIRE);
    if (st == 1 || st == 2) {
        char line[4096];
        int k = snprintf(line, sizeof(line), "{\"t\":\"submit\",\"q\":\"0x%llx\",\"ns\":%llu,\"cbs\":[", (unsigned long long)(uintptr_t)q,
                         (unsigned long long)now_ns());
        for (uint32_t i = 0; i < n && k < (int)sizeof(line) - 40; i++) k += snprintf(line + k, sizeof(line) - (size_t)k, "%s\"0x%llx\"", i ? "," : "", (unsigned long long)(uintptr_t)cbs[i]);
        k += snprintf(line + k, sizeof(line) - (size_t)k, "]}\n");
        pthread_mutex_lock(&x->lk);
        ev_write_locked(x, line, (size_t)k);
        pthread_mutex_unlock(&x->lk);
    }
    if (fc_tick_submit) vkb_fcap_tick(t, 1);
}

/* ---------- the reader: landed batches -> files ---------- */
static int landed(fc_dev *x, const fc_batch *b)
{
    if (b->off == ~0ull || !x->rmap) return 0;
    uint32_t v;
    memcpy(&v, (const void *)(x->rmap + b->off), 4);
    return v == b->tag;
}
static void write_shot(fc_dev *x, FILE *js, const fc_batch *b, fc_shot *s, int ok, uint32_t *k)
{
    fprintf(js, "{\"s\":%u,\"f\":%u,\"p\":%u,\"i\":%u,\"draws\":%u,\"a\":\"%s\",\"img\":\"0x%llx\",\"view\":\"0x%llx\",\"fmt\":%u,\"w\":%u,\"h\":%u,\"mip\":%u,"
                "\"layer\":%u",
            b->cbseq, b->frame, b->pass, b->cmd, b->draw, s->name, (unsigned long long)s->img, (unsigned long long)s->view, s->fmt, s->w, s->h, s->mip, s->layer);
    if (s->skip[0]) {
        fprintf(js, ",\"skip\":\"%s\"}\n", s->skip);
        return;
    }
    fprintf(js, ",\"sw\":%u,\"sh\":%u,\"mode\":\"%s\",\"bpt\":%u,\"landed\":%d", s->sw, s->sh, s->mode == 1 ? "blit" : "rows", s->bpt, ok);
    if (!ok) {
        fprintf(js, "}\n");
        return;
    }
    size_t tb = (size_t)s->sw * s->sh * s->bpt;
    uint8_t *raw = malloc(tb), *rgb = malloc((size_t)s->sw * s->sh * 3);
    if (!raw || !rgb) {
        free(raw), free(rgb);
        fprintf(js, ",\"err\":\"memory\"}\n");
        return;
    }
    const uint8_t *src = (const uint8_t *)(x->rmap + s->off);
    for (uint32_t y = 0; y < s->sh; y++)
        for (uint32_t c = 0; c < s->sw; c++) {
            uint32_t sx = s->mode == 1 ? c : (uint32_t)(((uint64_t)c * 2 + 1) * s->w / (2 * (uint64_t)s->sw));
            memcpy(raw + ((size_t)y * s->sw + c) * s->bpt, src + (size_t)y * s->rowbytes + (size_t)sx * s->bpt, s->bpt);
        }
    double mn[4] = {INFINITY, INFINITY, INFINITY, INFINITY}, mx[4] = {-INFINITY, -INFINITY, -INFINITY, -INFINITY}, v[4];
    uint32_t nc = 0, nz = 0, nan = 0;
    size_t nt = (size_t)s->sw * s->sh;
    for (size_t i = 0; i < nt; i++) {
        const uint8_t *p = raw + i * s->bpt;
        int z = 1;
        for (uint32_t j = 0; j < s->bpt; j++) z &= !p[j];
        nz += !z;
        memset(v, 0, sizeof(v));
        nc = decode(s->fmt, p, v);
        for (uint32_t j = 0; j < nc; j++) {
            if (isnan(v[j]) || isinf(v[j])) {
                nan++;
                continue;
            }
            if (v[j] < mn[j]) mn[j] = v[j];
            if (v[j] > mx[j]) mx[j] = v[j];
        }
    }
    int gray = nc == 1 || is_ds(s->fmt);
    for (size_t i = 0; i < nt; i++) {
        memset(v, 0, sizeof(v));
        decode(s->fmt, raw + i * s->bpt, v);
        for (uint32_t j = 0; j < 3; j++) {
            double q = gray ? v[0] : (j < nc ? v[j] : 0);
            if (gray || mx[gray ? 0 : j] > 1.0) { /* depth / uint / HDR: the shot's own range */
                uint32_t ch = gray ? 0 : j;
                double lo = mn[ch], hi = mx[ch];
                q = hi > lo ? (q - lo) / (hi - lo) : 0;
            }
            if (!(q >= 0)) q = 0;
            if (q > 1) q = 1;
            rgb[i * 3 + j] = (uint8_t)(q * 255.0 + 0.5);
        }
    }
    char p1[800];
    snprintf(p1, sizeof(p1), "%s/shots/s%05u.bin", x->dir, *k);
    FILE *f = fopen(p1, "wb");
    if (f) fwrite(raw, 1, tb, f), fclose(f);
    snprintf(p1, sizeof(p1), "%s/shots/s%05u.png", x->dir, *k);
    png_rgb(p1, rgb, s->sw, s->sh);
    fprintf(js, ",\"file\":\"shots/s%05u\",\"nz\":%u,\"nan\":%u,\"min\":[", *k, nz, nan);
    for (uint32_t j = 0; j < nc; j++) fprintf(js, "%s%.6g", j ? "," : "", isinf(mn[j]) ? 0 : mn[j]);
    fprintf(js, "],\"max\":[");
    for (uint32_t j = 0; j < nc; j++) fprintf(js, "%s%.6g", j ? "," : "", isinf(mx[j]) ? 0 : mx[j]);
    fprintf(js, "]}\n");
    (*k)++;
    free(raw), free(rgb);
}

static void finalize(fc_dev *x, fc_batch *bat, uint32_t nb, int timed_out)
{
    char p[800];
    FILE *js, *ind, *pr;
    snprintf(p, sizeof(p), "%s/shots.jsonl", x->dir);
    js = fopen(p, "w");
    snprintf(p, sizeof(p), "%s/ind.jsonl", x->dir);
    ind = fopen(p, "w");
    snprintf(p, sizeof(p), "%s/probes.jsonl", x->dir);
    pr = fopen(p, "w");
    uint32_t k = 0, nl = 0, nnot = 0;
    for (uint32_t i = 0; i < nb; i++) {
        fc_batch *b = &bat[i];
        int ok = landed(x, b);
        nl += ok, nnot += !ok;
        for (uint32_t j = 0; js && j < b->nshot; j++) write_shot(x, js, b, &b->shot[j], ok, &k);
        for (uint32_t j = 0; ind && j < b->nind; j++) {
            fc_indr *r = &b->ind[j];
            if (b->kind == 3) {
                uint32_t g[3] = {0, 0, 0};
                if (ok) memcpy(g, (const void *)(x->rmap + r->aoff), 12);
                fprintf(ind, "{\"s\":%u,\"f\":%u,\"i\":%u,\"k\":\"dispind\",\"landed\":%d,\"g\":[%u,%u,%u]}\n", b->cbseq, b->frame, r->cmd, ok, g[0], g[1], g[2]);
                continue;
            }
            fprintf(ind, "{\"s\":%u,\"f\":%u,\"p\":%u,\"i\":%u,\"d\":%u,\"k\":\"%s\",\"max\":%u,\"stride\":%u,\"landed\":%d", b->cbseq, b->frame, b->pass, r->cmd,
                    r->draw, dk[r->kind < 6 ? r->kind : 0], r->max, r->stride, ok);
            if (!ok || r->aoff == ~0ull) {
                fprintf(ind, "}\n");
                continue;
            }
            uint32_t cnt = r->max;
            if (r->has_count) {
                memcpy(&cnt, (const void *)(x->rmap + r->coff), 4);
                fprintf(ind, ",\"count\":%u", cnt);
            }
            uint32_t used = cnt < r->max ? cnt : r->max, nread = used < r->nrec ? used : r->nrec;
            int idx = r->kind == 3 || r->kind == 5;
            uint64_t isum = 0, elems = 0;
            uint32_t zi = 0;
            fprintf(ind, ",\"read\":%u,\"recs\":[", nread);
            for (uint32_t q = 0; q < nread; q++) {
                uint32_t w[5] = {0};
                memcpy(w, (const void *)(x->rmap + r->aoff + (uint64_t)q * r->stride), idx ? 20 : 16);
                isum += w[1], elems += (uint64_t)w[0] * w[1], zi += !w[1] || !w[0];
                if (q < 24) {
                    fprintf(ind, "%s[%u,%u,%u,%d", q ? "," : "", w[0], w[1], w[2], (int32_t)w[3]);
                    if (idx) fprintf(ind, ",%u", w[4]);
                    fprintf(ind, "]");
                }
            }
            fprintf(ind, "],\"inst_sum\":%llu,\"elems\":%llu,\"empty_recs\":%u}\n", (unsigned long long)isum, (unsigned long long)elems, zi);
        }
        for (uint32_t j = 0; pr && j < b->nprobe; j++) {
            fc_probe *q = &b->probe[j];
            fprintf(pr, "{\"s\":%u,\"f\":%u,\"p\":%u,\"d\":%u,\"i\":%u,\"pt\":%u,\"a\":\"%s\",\"img\":\"0x%llx\",\"fmt\":%u,\"px\":%u,\"py\":%u,\"landed\":%d",
                    b->cbseq, b->frame, b->pass, b->draw, b->cmd, q->pt, q->name, (unsigned long long)q->img, q->fmt, q->px, q->py, ok);
            if (ok) {
                const uint8_t *t = (const uint8_t *)(x->rmap + q->off);
                double v[4] = {0};
                uint32_t nc = decode(q->fmt, t, v);
                fprintf(pr, ",\"hex\":\"");
                for (uint32_t z = 0; z < q->bpt; z++) fprintf(pr, "%02x", t[z]);
                fprintf(pr, "\",\"v\":[");
                for (uint32_t z = 0; z < nc; z++) fprintf(pr, "%s%.7g", z ? "," : "", isfinite(v[z]) ? v[z] : -1e30);
                fprintf(pr, "]");
            }
            fprintf(pr, "}\n");
        }
        free(b->shot), free(b->ind), free(b->probe);
    }
    if (js) fclose(js);
    if (ind) fclose(ind);
    if (pr) fclose(pr);
    /* pipelines */
    snprintf(p, sizeof(p), "%s/pipelines.jsonl", x->dir);
    FILE *pf = fopen(p, "w");
    uint32_t np = 0;
    if (pf && ptab) {
        for (uint32_t i = 0; i < FC_PIPES; i++) {
            fc_pipe e;
            pthread_mutex_lock(&glk);
            e = ptab[i];
            pthread_mutex_unlock(&glk);
            if (!e.pipe) continue;
            np++;
            fprintf(pf, "{\"pipe\":\"0x%llx\",\"kind\":%u,\"vs\":\"h-%016llx\",\"fs\":\"h-%016llx\",\"cs\":\"h-%016llx\",\"gs\":\"h-%016llx\",\"lib\":%u,\"topo\":%u,"
                        "\"cull\":%u,\"ff\":%u,\"dt\":%u,\"dw\":%u,\"dc\":%u,\"st\":%u,\"rd\":%u,\"dyn\":%u,\"cwm\":[",
                    (unsigned long long)e.pipe, e.kind, (unsigned long long)e.vs, (unsigned long long)e.fs, (unsigned long long)e.cs, (unsigned long long)e.gs,
                    e.lib, e.topo, e.cull, e.front, e.dtest, e.dwrite, e.dcmp, e.stest, e.rdisc, e.dyn);
            for (uint32_t j = 0; j < e.nblend; j++) fprintf(pf, "%s%u", j ? "," : "", e.cwm[j]);
            fprintf(pf, "],\"blend\":[");
            for (uint32_t j = 0; j < e.nblend; j++) fprintf(pf, "%s%u", j ? "," : "", e.blend[j]);
            fprintf(pf, "],\"strides\":[");
            for (uint32_t j = 0; j < e.nstride; j++) fprintf(pf, "%s%u", j ? "," : "", e.stride[j]);
            fprintf(pf, "]}\n");
        }
    }
    if (pf) fclose(pf);
    snprintf(p, sizeof(p), "%s/done.txt", x->dir);
    FILE *d = fopen(p, "w");
    if (d) {
        fprintf(d, "capture %u: %u frame(s), %u command buffer(s), %u batch(es) landed, %u not landed%s, %u shot file(s), %u pass shot batch(es) over the "
                   "%u MiB budget, %u probe batch(es), %u indirect read(s), %u pipeline(s) known\n",
                x->cap, x->frames, x->cbseq, nl, nnot, timed_out ? " (timed out)" : "", k, x->budget_skips, fc_mb, x->probes, x->inds, np);
        fclose(d);
    }
    VKB_INFO("fcap: device %u: capture %u written to %s: %u command buffer(s), %u batch(es) landed, %u not, %u shot file(s), %u over budget", x->t->id, x->cap,
             x->dir, x->cbseq, nl, nnot, k, x->budget_skips);
}

static void *reader(void *arg)
{
    (void)arg;
    for (;;) {
        usleep(20000);
        uint64_t n = now_ns();
        for (uint32_t i = 0; i < VKB_MAX_TABLES; i++) {
            fc_dev *x = fdevs[i];
            if (!x || !x->on) continue;
            pthread_mutex_lock(&x->lk);
            if (x->state == 3 && n - x->armed_ns > 1000000000ull) x->timer = 1, open_cap(x, "timer");
            else if (x->state == 1 && x->timer && n - x->last_tick_ns >= (uint64_t)fc_ms * 1000000ull) tick_locked(x, "timer");
            if (x->state != 2) {
                pthread_mutex_unlock(&x->lk);
                continue;
            }
            int all = 1;
            for (uint32_t j = 0; j < x->nbat && all; j++) all = landed(x, &x->bat[j]) || x->bat[j].off == ~0ull;
            int to = n - x->closed_ns > 8000000000ull;
            if ((!all && !to) || (x->active && n - x->closed_ns < 15000000000ull)) {
                pthread_mutex_unlock(&x->lk);
                continue;
            }
            fc_batch *bat = x->bat;
            uint32_t nb = x->nbat;
            x->bat = NULL, x->nbat = 0, x->state = 4;
            if (x->ev) fflush(x->ev);
            pthread_mutex_unlock(&x->lk);
            finalize(x, bat, nb, !all);
            free(bat);
            pthread_mutex_lock(&x->lk);
            if (x->ev) fclose(x->ev), x->ev = NULL;
            x->state = 0;
            pthread_mutex_unlock(&x->lk);
        }
    }
    return NULL;
}

/* ---------- install ---------- */
static void env_u(const char *n, uint32_t *v)
{
    const char *s = vkb_srv_env(n);
    if (s && *s) *v = (uint32_t)strtoul(s, NULL, 10);
}
int vkb_fcap_wanted(const vkb_srv_table *t)
{
    const char *v = vkb_srv_env("VKBRIDGE_FCAP"), *pn = vkb_srv_env("VKBRIDGE_FCAP_PROC");
    if (!v || !*v || !strcmp(v, "0")) return 0;
    if (pn && *pn && !(t && t->proc && !strcmp(t->proc->comm, pn))) return 0;
    return 1;
}

#define W(f, slot, fn) \
    if (dt->f) x->slot = dt->f, dt->f = fn
void vkb_fcap_device_init(vkb_srv_table *t)
{
    if (!t || t->id >= VKB_MAX_TABLES || !vkb_fcap_wanted(t)) return;
    if (!vkb_cprobe_on(t)) VKB_WARN("fcap: device %u: descriptor tracking is not on: heap indices will not resolve", t->id);
    pthread_mutex_lock(&glk);
    if (!itab) {
        itab = calloc(FC_IMGS, sizeof(*itab)), vtab = calloc(FC_VIEWS, sizeof(*vtab)), btab = calloc(FC_BUFS, sizeof(*btab));
        ptab = calloc(FC_PIPES, sizeof(*ptab)), mtab = calloc(FC_MODS, sizeof(*mtab)), rptab = calloc(FC_RPS, sizeof(*rptab));
        fbtab = calloc(FC_FBS, sizeof(*fbtab));
        crc_init();
        handled_init();
        env_u("VKBRIDGE_FCAP_W", &fc_w), env_u("VKBRIDGE_FCAP_REC", &fc_rec), env_u("VKBRIDGE_FCAP_MB", &fc_mb), env_u("VKBRIDGE_FCAP_MS", &fc_ms);
        env_u("VKBRIDGE_FCAP_FRAMES", &fc_frames_def), env_u("VKBRIDGE_FCAP_SPAN", &fc_span), env_u("VKBRIDGE_FCAP_PROBE_MAX", &fc_probe_max);
        if (fc_w < 16) fc_w = 16;
        if (fc_mb < 8) fc_mb = 8;
        if (fc_mb > 2048) fc_mb = 2048;
        if (fc_span > 64) fc_span = 64;
        if (fc_frames_def < 1 || fc_frames_def > 4) fc_frames_def = 1;
        const char *tk = vkb_srv_env("VKBRIDGE_FCAP_TICK");
        fc_tick_submit = tk && !strcmp(tk, "submit");
        fc_npts_env = pts_parse(vkb_srv_env("VKBRIDGE_FCAP_PROBE"), fc_pts_env);
        fc_npts = fc_npts_env;
        memcpy(fc_pts, fc_pts_env, sizeof(fc_pts));
    }
    int okmem = itab && vtab && btab && ptab && mtab && rptab && fbtab;
    pthread_mutex_unlock(&glk);
    fc_dev *x = calloc(1, sizeof(*x));
    if (!x || !okmem) {
        free(x);
        VKB_WARN("fcap: device %u: out of memory; off", t->id);
        return;
    }
    pthread_mutex_init(&x->lk, NULL);
    x->t = t;
    vkb_dispatch *dt = &t->dt;
    W(vkCreateImage, n_ci, fc_CreateImage);
    W(vkCreateImageView, n_civ, fc_CreateImageView);
    W(vkCreateBuffer, n_cb, fc_CreateBuffer);
    W(vkGetBufferDeviceAddress, n_bda, fc_GetBufferDeviceAddress);
    W(vkCreateRenderPass, n_crp, fc_CreateRenderPass);
    W(vkCreateRenderPass2, n_crp2, fc_CreateRenderPass2);
    W(vkCreateFramebuffer, n_cfb, fc_CreateFramebuffer);
    W(vkCmdBindDescriptorSets, n_bds, fc_CmdBindDescriptorSets);
    W(vkCmdBindDescriptorSets2, n_bds2, fc_CmdBindDescriptorSets2);
    W(vkCmdPushConstants, n_pc, fc_CmdPushConstants);
    W(vkCmdPushDescriptorSet, n_pd, fc_CmdPushDescriptorSet);
    W(vkCmdBindVertexBuffers, n_bvb, fc_CmdBindVertexBuffers);
    W(vkCmdBindVertexBuffers2, n_bvb2, fc_CmdBindVertexBuffers2);
    W(vkCmdBindIndexBuffer, n_bib, fc_CmdBindIndexBuffer);
    W(vkCmdBindIndexBuffer2, n_bib2, fc_CmdBindIndexBuffer2);
    W(vkCmdDraw, n_d, fc_CmdDraw);
    W(vkCmdDrawIndexed, n_di, fc_CmdDrawIndexed);
    W(vkCmdDrawIndirect, n_dind, fc_CmdDrawIndirect);
    W(vkCmdDrawIndexedIndirect, n_diind, fc_CmdDrawIndexedIndirect);
    W(vkCmdDrawIndirectCount, n_dcnt, fc_CmdDrawIndirectCount);
    W(vkCmdDrawIndexedIndirectCount, n_dicnt, fc_CmdDrawIndexedIndirectCount);
    W(vkCmdDispatch, n_disp, fc_CmdDispatch);
    W(vkCmdDispatchBase, n_dispb, fc_CmdDispatchBase);
    W(vkCmdDispatchIndirect, n_dispi, fc_CmdDispatchIndirect);
    W(vkCmdBeginRendering, n_bdr, fc_CmdBeginRendering);
    W(vkCmdEndRendering, n_edr, fc_CmdEndRendering);
    W(vkCmdBeginRenderPass, n_brp, fc_CmdBeginRenderPass);
    W(vkCmdBeginRenderPass2, n_brp2, fc_CmdBeginRenderPass2);
    W(vkCmdEndRenderPass, n_erp, fc_CmdEndRenderPass);
    W(vkCmdEndRenderPass2, n_erp2, fc_CmdEndRenderPass2);
    W(vkCmdCopyBuffer, n_cpb, fc_CmdCopyBuffer);
    W(vkCmdCopyBuffer2, n_cpb2, fc_CmdCopyBuffer2);
    W(vkCmdFillBuffer, n_fill, fc_CmdFillBuffer);
    W(vkCmdUpdateBuffer, n_upd, fc_CmdUpdateBuffer);
    W(vkCmdCopyBufferToImage, n_cbi, fc_CmdCopyBufferToImage);
    W(vkCmdCopyBufferToImage2, n_cbi2, fc_CmdCopyBufferToImage2);
    W(vkCmdCopyImage, n_cpi, fc_CmdCopyImage);
    W(vkCmdCopyImage2, n_cpi2, fc_CmdCopyImage2);
    W(vkCmdBlitImage, n_blit, fc_CmdBlitImage);
    W(vkCmdBlitImage2, n_blit2, fc_CmdBlitImage2);
    W(vkCmdClearColorImage, n_clc, fc_CmdClearColorImage);
    W(vkCmdClearDepthStencilImage, n_clds, fc_CmdClearDepthStencilImage);
    W(vkCmdClearAttachments, n_cla, fc_CmdClearAttachments);
    W(vkCmdPipelineBarrier, n_pb, fc_CmdPipelineBarrier);
    W(vkCmdPipelineBarrier2, n_pb2, fc_CmdPipelineBarrier2);
    W(vkCmdBeginQuery, n_bq, fc_CmdBeginQuery);
    W(vkCmdEndQuery, n_eq, fc_CmdEndQuery);
    W(vkCmdSetViewport, n_svp, fc_CmdSetViewport);
    W(vkCmdSetScissor, n_ssc, fc_CmdSetScissor);
    W(vkCmdSetViewportWithCount, n_svpc, fc_CmdSetViewportWithCount);
    W(vkCmdSetScissorWithCount, n_sscc, fc_CmdSetScissorWithCount);
    W(vkCmdSetCullMode, n_scull, fc_CmdSetCullMode);
    W(vkCmdSetFrontFace, n_sff, fc_CmdSetFrontFace);
    W(vkCmdSetDepthTestEnable, n_sdt, fc_CmdSetDepthTestEnable);
    W(vkCmdSetDepthWriteEnable, n_sdw, fc_CmdSetDepthWriteEnable);
    W(vkCmdSetDepthCompareOp, n_sdc, fc_CmdSetDepthCompareOp);
    W(vkCmdSetStencilTestEnable, n_sst, fc_CmdSetStencilTestEnable);
    W(vkCmdSetPrimitiveTopology, n_stopo, fc_CmdSetPrimitiveTopology);
    W(vkCmdSetRasterizerDiscardEnable, n_srd, fc_CmdSetRasterizerDiscardEnable);
    W(vkCmdSetColorWriteMaskEXT, n_scwm, fc_CmdSetColorWriteMaskEXT);
    x->on = 1;
    fdevs[t->id] = x;
    __atomic_store_n(&vkb_fcap_any, 1, __ATOMIC_RELEASE);
    const char *dir = vkb_pcache_dir();
    VKB_INFO("fcap: device %u (%s): frame capture armed: touch %s/capture-now (a 2 in it: two frames); %u MiB ring at the first trigger, shots %u wide, "
             "%u indirect records, %u probe point(s), tick %s",
             t->id, t->proc ? t->proc->comm : "?", dir && *dir ? dir : ".", fc_mb, fc_w, fc_rec, fc_npts, fc_tick_submit ? "submit" : "acquire");
}

void vkb_fcap_device_init_outer(vkb_srv_table *t)
{
    fc_dev *x = t && t->id < VKB_MAX_TABLES ? fdevs[t->id] : NULL;
    if (!x || !x->on) return;
    vkb_dispatch *dt = &t->dt;
    W(vkCreateShaderModule, o_csm, fc_CreateShaderModule);
    W(vkCreateGraphicsPipelines, o_cgp, fc_CreateGraphicsPipelines);
    W(vkCreateComputePipelines, o_ccp, fc_CreateComputePipelines);
}
#undef W

void vkb_fcap_device_destroy(vkb_srv_table *t)
{
    fc_dev *x = t && t->id < VKB_MAX_TABLES ? fdevs[t->id] : NULL;
    if (!x) return;
    for (int k = 0; k < 400; k++) { /* a capture being written: wait for it (device idle: everything landed) */
        pthread_mutex_lock(&x->lk);
        int st = x->state;
        if (st == 2) x->closed_ns = 0; /* the reader writes now */
        pthread_mutex_unlock(&x->lk);
        if (st != 2 && st != 4) break;
        usleep(25000);
    }
    pthread_mutex_lock(&x->lk);
    x->on = 0;
    if (x->ring) {
        t->real.vkUnmapMemory(t->device, x->rmem);
        t->real.vkDestroyBuffer(t->device, x->ring, NULL);
        t->real.vkFreeMemory(t->device, x->rmem, NULL);
    }
    x->ring = VK_NULL_HANDLE, x->rmem = VK_NULL_HANDLE, x->rmap = NULL;
    for (uint32_t i = 0; i < x->nstage; i++) {
        t->real.vkDestroyImage(t->device, x->stage[i].im, NULL);
        t->real.vkFreeMemory(t->device, x->stage[i].mem, NULL);
    }
    x->nstage = 0;
    if (x->ev) fclose(x->ev), x->ev = NULL;
    pthread_mutex_unlock(&x->lk);
}
