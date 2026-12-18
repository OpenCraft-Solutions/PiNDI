/* Software scanout's work done by the graphics card (OpenGL ES), where there is one that can. */
#ifndef PLAYER_GPU_SCANOUT_H
#define PLAYER_GPU_SCANOUT_H

#include "common.h"

struct buf;
struct output;

void gpu_start(void);
bool gpu_buf_create(int w, int h, uint32_t fmt, struct buf *b);
void gpu_buf_destroy(struct buf *b);
struct buf *gpu_frame(struct output *o, const struct buf *b, double ar, const struct buf *ov, double ov_ar);

#endif
