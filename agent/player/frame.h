/* Getting frames to an output: buffers to fill, posting, planar conversions. */
#ifndef PLAYER_FRAME_H
#define PLAYER_FRAME_H

#include "common.h"

struct output;

bool post_frame(struct output *o, const NDIlib_video_frame_v2_t *v, uint64_t recv_us);
bool post_planar(struct output *o, const uint8_t *y, const uint8_t *u, const uint8_t *v, int ys, int cs,
                        int w, int h, bool is420, int64_t sent, uint64_t recv_us);
void request_splash(struct output *o);

#endif
