/* Receiving H.264 and L16 sound over RTP. */
#ifndef PLAYER_RTP_H
#define PLAYER_RTP_H

#include "common.h"

struct output;
struct h264_rx;

bool rtp_from_ok(struct output *o, const struct sockaddr_in *from);
void rtp_rtcp(struct h264_rx *r, const uint8_t *p, size_t n);
int64_t rtp_sent(const struct h264_rx *r, uint32_t ts);
void rtp_audio(struct output *o, struct h264_rx *r, float *abuf, size_t cap, bool play);

/* rtp_play.c */
int rtp_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on, int stats_ms,
             uint64_t splash_at);

#endif
