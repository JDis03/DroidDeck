#pragma once
/*
 * The top-left corner of the game's picture, for a program inside the session that asks for it.
 * Under gamescope the game's frames go from the GPU to this compositor and never become the pixels
 * of an X11 window, so a program that reads what an addon draws in that corner sees black there.
 *
 * The reader makes the file "droiddeck-corner" in XDG_RUNTIME_DIR, whole before it has its name,
 * says how much it wants (max_w x max_h) and keeps changing `beat`. This side looks for the file
 * once a second, maps it and copies each new game frame's corner for as long as `beat` changes.
 * Without a reader nothing is copied. The pixels follow the header, packed: w * 4 bytes a row.
 * `seq` is odd while they are written.
 */
#include <stddef.h>
#include <stdint.h>

#include "firstframe.h"

#define FRAMECORNER_FILE "droiddeck-corner"
#define FRAMECORNER_MAGIC 0x52434444u /* "DDCR" */
#define FRAMECORNER_VERSION 1u
#define FRAMECORNER_MAX_W 1024u
#define FRAMECORNER_MAX_H 512u

struct framecorner {
    uint32_t magic, version, size; /* size: of the whole file */
    uint32_t max_w, max_h;         /* reader: at most this much */
    uint32_t beat;                 /* reader: still wants frames */
    uint32_t seq;                  /* writer */
    uint32_t w, h;                 /* writer: what was copied */
    uint32_t frame_w, frame_h;     /* writer: the whole picture */
    uint32_t format;               /* writer: DRM fourcc of the pixels */
    uint64_t frames;               /* writer: frames published */
    uint8_t reserved[72];
};
_Static_assert(sizeof(struct framecorner) == 128 && offsetof(struct framecorner, frames) == 48, "shared layout");

/* One new frame of the game, finished by the GPU: one LINEAR 32-bit plane, else nothing happens. */
void framecorner_publish(struct dmabuf_cpu *cpu, int fd, uint32_t format, uint64_t modifier, int n_planes,
                         uint32_t offset, uint32_t stride, int32_t w, int32_t h, int64_t now_ns);
/* Forgets the reader's file. */
void framecorner_reset(void);
