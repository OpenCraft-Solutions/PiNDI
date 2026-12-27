/* Display buffers (DRM dumb buffers) and their pixel formats. */
#ifndef PLAYER_BUFFER_H
#define PLAYER_BUFFER_H

#include "common.h"

extern int drm_fd;
extern int wake_pipe[2];

struct buf {
    uint32_t fb, handle, pitch, fmt;
    int w, h;
    uint64_t size, uv_off; /* uv_off: CbCr plane offset for NV16 / NV12 */
    uint8_t *map;
    void *gpu; /* the graphics card's (gpu_scanout.c), or NULL */
};

int nv12_rows(int h);
bool buf_create(int w, int h, uint32_t fmt, struct buf *b);
bool buf_layout(int w, int h, uint32_t fmt, struct buf *b);
bool buf_create_cpu(int w, int h, uint32_t fmt, struct buf *b);
void buf_destroy(struct buf *b);
void uyvy_to_nv16(const uint8_t *s, uint8_t *y, uint8_t *uv, int w);

#endif
