/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Pipeline recipes (prototype: the recording and the file; no layer hooks yet). See server_recipe.c. */
#ifndef VKB_SERVER_RECIPE_H
#define VKB_SERVER_RECIPE_H

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

enum {
    VKB_RCP_CODE = 1,   /* a shader module's SPIR-V */
    VKB_RCP_SAMPLER,    /* VkSamplerCreateInfo (an immutable sampler of a set layout) */
    VKB_RCP_SETL,       /* VkDescriptorSetLayoutCreateInfo, immutable samplers as ids */
    VKB_RCP_PIPEL,      /* VkPipelineLayoutCreateInfo, set layouts as ids */
    VKB_RCP_RP,         /* VkRenderPassCreateInfo */
    VKB_RCP_GFX,        /* VkGraphicsPipelineCreateInfo, modules / layout / render pass as ids */
    VKB_RCP_COMP,       /* VkComputePipelineCreateInfo, module / layout as ids (format version 2, 12-09) */
    VKB_RCP_KINDS
};

typedef struct vkb_rcp vkb_rcp;

typedef struct vkb_rcp_stats {
    uint64_t records[VKB_RCP_KINDS]; /* in the file: loaded + written this time */
    uint64_t written;                /* records written this time */
    uint64_t gfx_new, gfx_known, gfx_refused;
    uint64_t comp_new, comp_known, comp_refused;
    uint64_t dropped_bytes;          /* a torn tail cut off at open */
    uint64_t bytes;                  /* the file's size with what was written (buffered included) */
    int full;                        /* a record was refused at the limit (vkb_rcp_set_max) */
} vkb_rcp_stats;

/* Opens (or starts) the recipe file. fp: what the recorded create infos depend on besides the game (the translator's
 * engine name + version, the bridge's exposed features); a file of another fp is set aside as <path>.old and a new one
 * begun. NULL on an error (why says it). */
vkb_rcp *vkb_rcp_open(const char *path, uint64_t fp, char *why, size_t cap);
/* ro: read what the file holds (a torn tail left out in memory only), never write, never set it aside: for a device while another
 * device of this process records the same file (its writes would interleave with the writer's buffered records). */
vkb_rcp *vkb_rcp_open_ro(const char *path, uint64_t fp, char *why, size_t cap);
/* The writer's role handed between devices of one file (server_recipe_layer.c). On a read-only one, vkb_rcp_set_pending keeps
 * the records of the objects it makes (code, samplers, layouts, render passes; never pipelines) in memory, up to max_bytes, so
 * the handles name them; vkb_rcp_adopt(dst, src) writes src's kept records into dst (a writer open of the same file, those it
 * lacks) and gives dst src's handles whose records dst holds: returns the records written. vkb_rcp_to_ro: a writer's buffered
 * records into the file, the file closed; from then on it reads only (its ids and handles stay). */
void vkb_rcp_set_pending(vkb_rcp *r, size_t max_bytes);
size_t vkb_rcp_adopt(vkb_rcp *dst, const vkb_rcp *src);
void vkb_rcp_to_ro(vkb_rcp *r);
void vkb_rcp_close(vkb_rcp *r);
void vkb_rcp_get_stats(const vkb_rcp *r, vkb_rcp_stats *s);
void vkb_rcp_set_max(vkb_rcp *r, uint64_t bytes); /* the file's limit: past it nothing more is recorded (0: none) */
/* on: shader code and graphics pipelines are not written (a compile burst, server_recipe_layer.c), samplers, layouts and render
 * passes still are; vkb_rcp_module still gives the handle its id, vkb_rcp_gfx returns 2 with the pipeline's id */
void vkb_rcp_set_hold(vkb_rcp *r, int on);
void vkb_rcp_flush(vkb_rcp *r);                   /* records written so far into the file (they are buffered) */
int vkb_rcp_loaded(const vkb_rcp *r, uint64_t id); /* 1: the record was in the file at the open (another session's) */
int vkb_rcp_has(const vkb_rcp *r, uint64_t id);    /* 1: the record is in the file (loaded or written now) */
size_t vkb_rcp_count(const vkb_rcp *r, int kind, int (*pred)(void *u, uint64_t id), void *u); /* records of a kind (pred: those it takes) */

/* The objects a pipeline names, as they are made (h: the handle the layer above sees). Each returns the object's
 * content id (0: not recordable, e.g. a sampler with a YCbCr conversion). vkb_rcp_forget at its destroy. */
uint64_t vkb_rcp_module(vkb_rcp *r, uint64_t h, const uint32_t *code, size_t size);
uint64_t vkb_rcp_sampler(vkb_rcp *r, uint64_t h, const VkSamplerCreateInfo *ci);
uint64_t vkb_rcp_set_layout(vkb_rcp *r, uint64_t h, const VkDescriptorSetLayoutCreateInfo *ci);
uint64_t vkb_rcp_pipe_layout(vkb_rcp *r, uint64_t h, const VkPipelineLayoutCreateInfo *ci);
uint64_t vkb_rcp_render_pass(vkb_rcp *r, uint64_t h, const VkRenderPassCreateInfo *ci);
void vkb_rcp_forget(vkb_rcp *r, uint64_t h);

/* A graphics pipeline create: 1 recorded now, 0 already in the recipe, -1 not recordable (a handle it names was not seen,
 * a module whose code was held, a pipeline library link, the file at its limit), 2 held (vkb_rcp_set_hold), -2 a new one on a
 * read-only open (not written). id (optional): its content id. */
int vkb_rcp_gfx(vkb_rcp *r, const VkGraphicsPipelineCreateInfo *ci, uint64_t *id);
/* A compute pipeline create: the same returns. */
int vkb_rcp_comp(vkb_rcp *r, const VkComputePipelineCreateInfo *ci, uint64_t *id);

/* Replay: every record of a file of this fp, in recorded order, decoded, handles resolved to what the callbacks made.
 * make() gets the create info with real handles (code/size for CODE) and returns the handle it made (0: failed);
 * for VKB_RCP_GFX the handle is not kept (the caller destroys its pipeline itself, the cache keeps the compile).
 * drop() destroys the objects make() returned, at the end. Returns the GFX records made, -1 when the file is not one
 * of this fp. skipped: GFX records left out (an object they name failed or is missing). */
typedef uint64_t (*vkb_rcp_make_fn)(void *u, int kind, uint64_t id, const void *ci, const uint32_t *code, size_t size);
typedef void (*vkb_rcp_drop_fn)(void *u, int kind, uint64_t handle);
long vkb_rcp_replay(const char *path, uint64_t fp, vkb_rcp_make_fn make, vkb_rcp_drop_fn drop, void *u, uint64_t *skipped);

/* The replay as the server runs it: graphics and compute records in file order; want(u, id) first (1 make it, 0 skip it - none of its objects
 * are made -, -1 stop); make() of a graphics record may return VKB_RCP_STOP to stop. Objects are made when a wanted record
 * names them and kept while it has fewer than keep_max alive (0: no limit), else all dropped (made again when named again). */
#define VKB_RCP_STOP (~(uint64_t)0)
typedef struct vkb_rcp_replay_ops {
    vkb_rcp_make_fn make;
    vkb_rcp_drop_fn drop;
    int (*want)(void *u, uint64_t gfx_id);
    size_t keep_max;
    unsigned part, nparts; /* W4: nparts > 1 = this caller takes the pipeline records whose index % nparts == part (one thread of N) */
} vkb_rcp_replay_ops;
typedef struct vkb_rcp_replay_stats {
    uint64_t gfx;      /* graphics records in the file */
    uint64_t comp;     /* compute records in the file (want/make get them in file order with the graphics ones) */
    uint64_t made;     /* made (make() returned a handle) */
    uint64_t unwanted; /* skipped by want() */
    uint64_t missing;  /* left out: an object it names failed, or it did not decode */
    uint64_t failed;   /* make() returned 0 */
    uint64_t drops;    /* times every object was dropped at keep_max */
    uint64_t objects_peak;
    int stopped;
    int cut; /* the file got shorter under the replay (read with pread): what was past the cut left out */
} vkb_rcp_replay_stats;
long vkb_rcp_replay2(const char *path, uint64_t fp, const vkb_rcp_replay_ops *ops, void *u, vkb_rcp_replay_stats *st);
/* the same over a file in memory (vkb_rcp_load; the caller frees it). The server's replays read the file with pread instead (replay2) */
uint8_t *vkb_rcp_load(const char *path, uint64_t fp, size_t *len);
long vkb_rcp_replay_buf(const uint8_t *buf, size_t len, const vkb_rcp_replay_ops *ops, void *u, vkb_rcp_replay_stats *st);

/* Content id of a graphics create info as it is (handles taken as they are): the replay's check that it rebuilt the same
 * create info (tests). */
uint64_t vkb_rcp_comp_id_raw(const VkComputePipelineCreateInfo *ci, uint64_t module_id, uint64_t layout_id);
uint64_t vkb_rcp_gfx_id_raw(const VkGraphicsPipelineCreateInfo *ci, const uint64_t *module_ids, uint64_t layout_id, uint64_t rp_id);

#endif
