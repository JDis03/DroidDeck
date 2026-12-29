/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 ASEbrahim and MaliBridge contributors
 *
 * server_lostlog.c: what a lost device was given, for the log at its loss (ledger row 225). The
 * records are written on the submit path (server_lost.c's wrappers, beneath every layer) with plain
 * and relaxed atomic stores only: no lock, no wait, no driver call. See server_lostlog.c.
 */
#ifndef VKB_LOSTLOG_H
#define VKB_LOSTLOG_H

#include "vkb_server.h"

#define VKB_LL_RING 32  /* submissions kept per device (a power of two) */
#define VKB_LL_DONE 32  /* finished answers kept per device (a power of two) */
#define VKB_LL_CBS 16   /* command buffers named per submission (a player log: 12 in the one 0.047 s before a write fault) */
#define VKB_LL_PIPES 16 /* pipelines named per command buffer: the distinct ones, last bound first (a player log: 48 dispatches in one
                          * RE8 command buffer named 4 pipelines) */
#define VKB_LL_WRITES 4 /* images a command buffer writes, named: render targets, BC destinations */
#define VKB_LL_IN_DRIVER 1 /* a submission's answer while the driver's call has not returned */
#define VKB_LL_WORK 8   /* submissions with work kept per device past the ring (VKBRIDGE_LL_KEEP): the last ones whose command buffers
                          * held draws, dispatches or copies (a Mali-G925 tablet, ER 12-01: vkd3d-proton's small submissions pushed the
                          * one with the work out of the 32 within milliseconds, every record listed 'pipelines: none bound') */
#define VKB_LL_QUEUES 4 /* ... and each queue's newest (the first VKB_LL_QUEUES queues a device submits to) */
#define VKB_LL_SEMS 3   /* semaphores named per submission: waits and signals each (the first, across its batches) */

typedef struct vkb_ll_sub {
    uint32_t seq;         /* 0 while written; else its number (1, 2, ...) */
    uint8_t kind;         /* 0 vkQueueSubmit, 1 vkQueueSubmit2, 2 vkQueueBindSparse */
    uint16_t nbatch, ncb, nwait, nsig;
    int32_t r;            /* the driver's answer (VKB_LL_IN_DRIVER: not returned yet) */
    uint64_t t_ns;        /* CLOCK_MONOTONIC */
    uint64_t queue, fence, sig_sem, sig_val;
    uint64_t cb[VKB_LL_CBS];
    /* what it waits for and what it signals (the first VKB_LL_SEMS of each, value 0 for a binary semaphore or none given): a
     * queue blocked on a wait nothing signals is told from a job that runs too long (a player log: Kena on a Mali-G1-Ultra, a
     * timeline stuck one value short for 85 s, no loss, nothing in the log saying what the submission waited for) */
    uint8_t nw, ns;
    uint64_t wsem[VKB_LL_SEMS], wval[VKB_LL_SEMS], ssem[VKB_LL_SEMS], sval[VKB_LL_SEMS];
} vkb_ll_sub;

typedef struct vkb_ll_done {
    uint64_t h, v; /* a fence (v 0) or a semaphore reached v, as a wait or a fence status said */
    uint32_t after; /* submissions recorded when it said so: it covers those (a fence is reset before it is submitted again) */
} vkb_ll_done;

typedef struct vkb_ll {
    vkb_srv_table *t;
    uint32_t n;                      /* submissions recorded */
    vkb_ll_sub ring[VKB_LL_RING];
    uint32_t dn;
    vkb_ll_done done[VKB_LL_DONE];
    const char *said;                /* a lost answer not confirmed (server_lost.c suspect); NULL: none */
    uint64_t said_ns;
    int reported;                    /* the record is written (or being written) */
    volatile int helper;             /* 0 none, 1 the helper thread runs, 2 it is done */
    char why[200];
    int driver_said;                 /* the driver itself said lost: its fault report is asked for */
    uint64_t lost_ns;
    PFN_vkGetDeviceFaultInfoEXT fault_info;
    uint64_t hang_last_ns;           /* the last GPU wait of 5 s or more (vkb_ll_hang): an episode goes on while they come < 60 s apart */
    int hang_n;                      /* hang episodes recorded */
    /* the driver's own GPU fault lines (vkb_ll_driver_log): a burst = lines less than 2 s apart; a fault record on its first */
    uint64_t fe_last_ns;
    uint32_t fe_lines, fe_bursts, fe_records;
    uint64_t fe_count_ns; /* the last count line past the record cap (0: none yet), and what it had counted */
    uint32_t fe_count_lines, fe_count_bursts;
    volatile int fhelper;            /* fault records' threads still running */
    PFN_vkGetSemaphoreCounterValue sem_value; /* beneath every layer (server_lost.c): a fault record reads the app's timelines */
    /* RWHO (server_rwho.c, VKBRIDGE_RWHO=1): READ fault lines on this device, the last one recorded (its 64-byte line, when) */
    uint32_t rw_lines, rw_recs;
    uint64_t rw_line, rw_ns;
    /* kept past the ring (VKBRIDGE_LL_KEEP, default on): copies, written as the ring's entries (seq 0 while written) */
    int keep;
    uint32_t wn;                     /* submissions with work kept */
    vkb_ll_sub work[VKB_LL_WORK];
    uint64_t qh[VKB_LL_QUEUES];      /* the queues, claimed in submission order (0 free) */
    vkb_ll_sub qlast[VKB_LL_QUEUES]; /* each one's newest */
} vkb_ll;

/* server_lost.c's calls */
vkb_ll *vkb_ll_device_init(vkb_srv_table *t);
void vkb_ll_device_destroy(vkb_ll *l); /* the record of a device said lost and never confirmed, then freed */
int vkb_ll_busy(vkb_ll *l, double wait_s); /* the helper still runs after waiting up to wait_s */
void vkb_ll_lost(vkb_ll *l, const char *why, int driver_said); /* at the latch: the record on a helper thread */
void vkb_ll_said(vkb_ll *l, const char *what);
void vkb_ll_unsaid(vkb_ll *l);
/* before the driver's call (a submission that blocks in the driver is named too), then its answer */
vkb_ll_sub *vkb_ll_submit(vkb_ll *l, int kind, VkQueue q, uint32_t n, const void *infos, VkFence f);
void vkb_ll_keep(vkb_ll *l, const vkb_ll_sub *e); /* the copies past the ring (server_lostlog.c) */
static inline void vkb_ll_answer(vkb_ll *l, vkb_ll_sub *e, VkResult r)
{
    if (!e) return;
    __atomic_store_n(&e->r, (int32_t)r, __ATOMIC_RELAXED);
    if (l->keep) vkb_ll_keep(l, e); /* with its answer: a copy is never 'still in the driver' */
}
void vkb_ll_fences_done(vkb_ll *l, uint32_t n, const VkFence *f, VkBool32 all);
void vkb_ll_sems_done(vkb_ll *l, const VkSemaphoreWaitInfo *wi);
/* a GPU wait of VKB_HANG_REC_MS or more (server_lost.c vkb_lost_hang): the ring now, written as a hang record on a new thread */
void vkb_ll_hang(vkb_ll *l, const char *what, uint64_t h, uint64_t v, int by, VkDevice d, PFN_vkGetSemaphoreCounterValue gv);
/* a semaphore made as a timeline (server_lost.c's vkCreateSemaphore, beneath every layer): only those have their value read by a
 * hang record (reading a binary semaphore's is not allowed) */
void vkb_ll_sem_made(VkSemaphore s, int timeline);
/* The fault record: a line of the driver's own log in this process (liblog's process logger, Android 11+; the host tests'
 * VKBRIDGE_TEST_DRIVER_LOG) that says a GPU job faulted while the driver keeps the device (Mali 'GROUP_ERROR_FATAL', MediaTek
 * 'MTK_SUPPRESS_DEVICE_LOST ... broadcast_queues_reinitialize ... needs_reinitialization'): any thread, memory only there */
void vkb_ll_driver_log(int prio, const char *tag, const char *msg);
void vkb_ll_after_submit(vkb_ll *l); /* server_lost.c, after each submission: the host tests' imitated driver line */
/* what a command buffer's stream did beyond its own commands, while server_conn.c replays it (thread-local, this thread's
 * replay only): the bridge's own dispatches (BC converters), the images it writes (kind: 1 colour target, 2 depth/stencil
 * target, 3 BC destination) */
void vkb_ll_cb_begin(void);
void vkb_ll_note_bridge_dispatch(VkCommandBuffer cb, uint32_t n);
void vkb_ll_note_write_image(VkCommandBuffer cb, uint64_t image, int kind);
/* server_lost.c's create wrappers, beneath every layer: what an image, a view and a framebuffer are (for the written images) */
void vkb_ll_image_made(VkImage im, const VkImageCreateInfo *ci);
void vkb_ll_view_made(VkImageView v, VkImage im, VkFormat f);
void vkb_ll_fb_made(VkFramebuffer fb, const VkFramebufferCreateInfo *ci);
void vkb_ll_render_pass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi);
void vkb_ll_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri);
/* RWHO (server_rwho.c; VKBRIDGE_RWHO=1, a diagnostic, off by default): for a GPU READ fault line, the pipelines bound and the pushed
 * values equal to the faulting address in the submissions in flight, and the buffer whose device address range holds it. */
typedef struct vkb_rwho_sub {
    uint64_t cb[VKB_LL_CBS];
    uint32_t ncb, seq;
    uint64_t t_ns;
    char state[160]; /* "running: its timeline ...", "not seen finished", ... */
} vkb_rwho_sub;
extern int vkb_rwho_on;                       /* some device has the hooks */
int vkb_rwho_installed(const vkb_srv_table *t);
void vkb_rwho_said_on(const vkb_srv_table *t); /* its line, once the device has its id */
int vkb_rwho_max(void);                       /* records a run (VKBRIDGE_RWHO_MAX, 12) */
void vkb_rwho_explain(uint32_t id, int pid, const char *comm, uint64_t va, const char *src, const vkb_rwho_sub *subs, uint32_t nsub,
                      uint64_t line_ns);
void vkb_rwho_pipeline(uint64_t p, const uint64_t *h, const uint32_t *stg, uint32_t nh); /* the compile guard's stage hashes */
uint64_t vkb_rwho_test_last_bda(void);        /* host tests: '{bda}' in an imitated driver line */
/* server_lostlog.c: a pipeline's stage hashes as "cs h-..." (0: not in its table) */
int vkb_ll_pipe_hashes(uint64_t p, char *out, size_t cap);
/* server_wait.c: the highest value submitted to signal semaphore s and its age; 0: not tracked */
int vkb_wait_sig_submitted(uint64_t s, uint64_t *v, double *age_s);

#endif
