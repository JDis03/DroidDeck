/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What a server thread's current driver call was given, for the crash line (server_crashctx.c,
 * server_main.c). The generated handlers of a few commands note their arguments right before the
 * driver's call: plain stores into thread-local memory, nothing waits, nothing is looked up. Only
 * the crash handler reads them (and the records server_crashctx.c keeps of recently made images,
 * memory and pipelines, which it looks the noted handles up in).
 */
#ifndef VKB_CRASHCTX_H
#define VKB_CRASHCTX_H

#include <stdint.h>
#include <vulkan/vulkan.h>

enum { VKB_ARGS_NONE = 0, VKB_ARGS_BIND_IMAGE = 1, VKB_ARGS_BIND_IMAGE2 = 2, VKB_ARGS_ALLOC = 3, VKB_ARGS_BARRIER2 = 4 };

typedef struct vkb_srv_args {
    uint32_t kind; /* VKB_ARGS_*: cleared at each request (server_conn.c run_request) */
    uint32_t n;
    uint64_t a, b, c, d;
    const void *p; /* the call's own array (alive while the call runs); for an allocation, its path (a literal) */
} vkb_srv_args;
/* Elden Ring piece 2 (d): the thread-locals every request touches (run_request) in ONE thread-local struct: the NDK build (API 26)
 * has emulated TLS, where each __thread variable is a __emutls_get_address call; one struct = one call. The names stay (macros). */
struct vkb_srv_table;
typedef struct vkb_srv_tls {
    vkb_srv_args args_now;          /* vkb_srv_args_now */
    const char *current_cmd;        /* vkb_srv_current_cmd: the request's name, for the crash line */
    struct vkb_srv_table *table;    /* vkb_srv_current_table() */
    char crash_detail[512];         /* vkb_srv_crash_detail */
    void *dg_rd;                    /* server_descgrow.c: this thread's reader mark (found with the table: no second lookup) */
} vkb_srv_tls;
extern __thread vkb_srv_tls vkb_srv_tl; /* server_conn.c */
#define vkb_srv_args_now (vkb_srv_tl.args_now)
#define vkb_srv_current_cmd (vkb_srv_tl.current_cmd)
#define vkb_srv_crash_detail (vkb_srv_tl.crash_detail)

/* Inside a command buffer's replay (server_conn.c vkb_sv_vkEndCommandBuffer, which clears them at
 * its start): the pipelines the stream has bound so far and the last vkCmdSetLineWidth. */
extern __thread uint64_t vkb_srv_replay_gfx, vkb_srv_replay_comp;
extern __thread float vkb_srv_replay_lw;
extern __thread uint32_t vkb_srv_replay_lw_set;

static inline void vkb_srv_note_bind_image(VkImage image, VkDeviceMemory memory, VkDeviceSize offset)
{
    vkb_srv_args_now.a = (uint64_t)(uintptr_t)image;
    vkb_srv_args_now.b = (uint64_t)(uintptr_t)memory;
    vkb_srv_args_now.c = (uint64_t)offset;
    vkb_srv_args_now.kind = VKB_ARGS_BIND_IMAGE;
}

static inline void vkb_srv_note_bind_image2(uint32_t n, const VkBindImageMemoryInfo *infos)
{
    vkb_srv_args_now.n = n;
    vkb_srv_args_now.p = infos;
    vkb_srv_args_now.kind = VKB_ARGS_BIND_IMAGE2;
}

/* vkAllocateMemory (server_memory.c), before the driver's calls: size, memory type, the dedicated
 * image, how it is made (a string literal) and the dma-buf's inode (an import's fd, or the export
 * emulation's pages once it has them; 0 none). a player log: the one server died in Mali's
 * vkAllocateMemory with two dma-buf allocations in flight and the line could not say which. */
static inline void vkb_srv_note_alloc(uint64_t size, uint32_t type, uint64_t dedicated_image, const char *path, uint64_t ino)
{
    vkb_srv_args_now.a = size;
    vkb_srv_args_now.b = type;
    vkb_srv_args_now.c = dedicated_image;
    vkb_srv_args_now.d = ino;
    vkb_srv_args_now.p = path;
    vkb_srv_args_now.kind = VKB_ARGS_ALLOC;
}

/* vkCmdPipelineBarrier2 (replayed): how big the call is. A Mali-G925 tablet 11-21, Silent Hill 2: the server died with
 * 'stack corruption detected' inside Mali's vkCmdPipelineBarrier2 during a replay; a count the driver copies onto its stack is the
 * candidate. a = memory barriers, b = buffer barriers, n = image barriers, c = dependency flags, d = the first pNext sType. */
static inline void vkb_srv_note_barrier2(const VkDependencyInfo *d)
{
    if (!d) return;
    vkb_srv_args_now.a = d->memoryBarrierCount;
    vkb_srv_args_now.b = d->bufferMemoryBarrierCount;
    vkb_srv_args_now.n = d->imageMemoryBarrierCount;
    vkb_srv_args_now.c = d->dependencyFlags;
    vkb_srv_args_now.d = d->pNext ? (uint64_t)((const VkBaseInStructure *)d->pNext)->sType : 0;
    vkb_srv_args_now.p = d;
    vkb_srv_args_now.kind = VKB_ARGS_BARRIER2;
}

/* Returns non-zero to leave the bind out: VK_NULL_HANDLE (invalid; RADV crashes on it), which also
 * leaves its bind point with nothing bound, so the draws after it are left out too (server_conn.c). */
static inline int vkb_srv_note_bind_pipeline(VkPipelineBindPoint bp, VkPipeline p)
{
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) vkb_srv_replay_gfx = (uint64_t)(uintptr_t)p;
    else if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) vkb_srv_replay_comp = (uint64_t)(uintptr_t)p;
    return p == VK_NULL_HANDLE;
}

static inline void vkb_srv_note_line_width(float w)
{
    vkb_srv_replay_lw = w;
    vkb_srv_replay_lw_set = 1;
}

/* vkCreateImage, after the driver made it: recorded with what the driver asks for it (and its DRM
 * format modifier) and the format and tiling the client asked for. */
struct vkb_srv_call;
void vkb_srv_note_image(struct vkb_srv_call *c, VkDevice device, const VkImageCreateInfo *ci, VkImage image, VkFormat asked_format,
                        VkImageTiling asked_tiling);

/* vkCreateGraphicsPipelines: what the first VKB_PIPE_SNAP create infos asked for, taken before the
 * driver's call (the emulations rewrite the infos in place), recorded with the handles after it. */
#define VKB_PIPE_SNAP 8
typedef struct vkb_srv_pipe_snap {
    float line_width;
    uint8_t has_rs, dyn_line_width, topology, polygon_mode;
} vkb_srv_pipe_snap;
void vkb_srv_note_pipelines_pre(vkb_srv_pipe_snap *s, uint32_t n, const VkGraphicsPipelineCreateInfo *ci);
void vkb_srv_note_pipelines(const vkb_srv_pipe_snap *s, uint32_t n, const VkPipeline *out);

#endif
