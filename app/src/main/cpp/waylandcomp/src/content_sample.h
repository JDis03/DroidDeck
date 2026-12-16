#pragma once
/*
 * The content check of the compositor's first frames (LOG-REVIEW 7, the A1 family: frames reach the compositor and the
 * screen shows black or one colour, e.g. Zink drawing black while frames flow). For the first CS_FRAMES drawn frames after a
 * session's reset, every CS_EVERY-th frame the biggest opaque picture is blitted down to CS_W x CS_H inside the frame's own
 * command buffer (vk_present.c) and read after the frame fence the compositor waits on anyway: 144 pixels, no new wait.
 * This file decides when to sample and what to log; it has no Vulkan in it (host-tested).
 */
#include <stddef.h>
#include <stdint.h>

#define CS_W 16
#define CS_H 9
#define CS_EVERY 30
#define CS_FRAMES 3600

void cs_reset(void);
/* Per drawn frame: 1 when this one is to be sampled. */
int cs_want(void);
/* 1: every pixel within 2 per channel of the first (*colour = 0xRRGGBB); 0: varied (luma range in *lmin..*lmax). */
int cs_classify(const uint32_t *bgra, int n, uint32_t *colour, int *lmin, int *lmax);
/* A sample's pixels (B,G,R,A bytes); writes the line to log into out ("" when nothing new) - the first sample, a change
 * between one colour and varied (or of the one colour), and a summary with the window's last sample. */
void cs_feed(const uint32_t *bgra, int n, int src_w, int src_h, char *out, size_t len);

/*
 * Black while presenting (BLACKDET 11-25): frames reach the compositor, the log says 'a game drew frames', and the picture stays
 * black (sound only). For the whole session, at most every BW_EVERY_MS the presented picture's 16x9 sample (the same blit and read
 * as the first-frames check above, taken from the frame's own command buffer and fence) is averaged; BW_NEED dark samples in a row
 * (mean luma <= BW_DARK) at >= BW_MIN_RATE presents/s log one line per episode, and one line when it ends.
 */
#define BW_EVERY_MS 5000
#define BW_NEED 3
#define BW_DARK 2
#define BW_MIN_RATE 10

void bw_reset(void);
/* Per drawn frame. */
void bw_present(void);
/* Per drawn frame, with CLOCK_MONOTONIC in ms: 1 when this frame is to be sampled (the first call only starts the clock). */
int bw_want(uint64_t now_ms);
/* The sample's pixels; writes the line to log into out ("" when nothing new). */
void bw_feed(const uint32_t *bgra, int n, uint64_t now_ms, char *out, size_t len);
