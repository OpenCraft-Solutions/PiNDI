/* Placing buffers on planes: rotation, brightness, fitting, commits. */
#ifndef PLAYER_PLANE_H
#define PLAYER_PLANE_H

#include "common.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct buf;
struct output;

uint64_t rotation_value(struct output *o);
void set_brightness(struct output *o);
void add_plane(drmModeAtomicReq *req, struct output *o, struct buf *b, int dx, int dy, int dw, int dh);
void fit_rect(const struct output *o, double ar, int *x, int *y, int *w, int *h);
bool commit_buf(struct output *o, struct buf *b, double ar, int kind);

#endif
