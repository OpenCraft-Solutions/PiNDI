/* Feeding the hardware decoder and taking its pictures. */
#ifndef PLAYER_HWDEC_STREAM_H
#define PLAYER_HWDEC_STREAM_H

#include "common.h"

struct hwdec;
struct output;

void hwdec_poll(struct output *o, struct hwdec *d, int wait_ms);
bool hwdec_queue(struct output *o, struct hwdec *d, const uint8_t *pre, size_t pre_len, const uint8_t *data,
                        size_t len, bool key, int64_t sent, uint64_t recv_us);
bool hwdec_feed(struct output *o, struct hwdec *d, const NDIlib_video_frame_v2_t *v, uint64_t recv_us);

#endif
