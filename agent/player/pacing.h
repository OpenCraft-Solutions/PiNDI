/* Frame pacing: showing pictures at their time on the vblank cadence. */
#ifndef PLAYER_PACING_H
#define PLAYER_PACING_H

#include "common.h"

struct output;

uint64_t clock_us(clockid_t id);
double refresh_us(const struct output *o);
int64_t frame_pts(const NDIlib_video_frame_v2_t *v);
void pace_note(struct output *o, int idx);
double pace_due(struct output *o, int idx);
void on_vblank(int fd, uint64_t seq, uint64_t ns, uint64_t data);
void cadence_add(struct output *o, uint64_t flip_us);

#endif
