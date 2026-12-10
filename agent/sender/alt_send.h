/* RTP and SRT outputs: encoding and sending a picture. */
#ifndef SENDER_ALT_SEND_H
#define SENDER_ALT_SEND_H

#include "common.h"

struct pipeline;

void alt_drain(struct pipeline *pl);
void alt_step(struct pipeline *pl, int i, const NDIlib_video_frame_v2_t *f);

#endif
