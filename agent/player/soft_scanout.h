/* Software scanout, for displays that can only show RGB at the screen's size. */
#ifndef PLAYER_SOFT_SCANOUT_H
#define PLAYER_SOFT_SCANOUT_H

#include "common.h"

struct buf;
struct output;

struct buf *soft_frame(struct output *o, const struct buf *b, double ar, const struct buf *ov, double ov_ar);
bool soft_buf_create(int w, int h, uint32_t fmt, struct buf *b);
void soft_colours(int h, int k[4]);
void soft_shown(struct output *o);
void soft_free(struct output *o);

#endif
