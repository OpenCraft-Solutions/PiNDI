/* Receiving H.264 and L16 sound over RTP. */
#ifndef PLAYER_RTP_H
#define PLAYER_RTP_H

#include "common.h"

struct output;

bool rtp_from_ok(struct output *o, const struct sockaddr_in *from);
int rtp_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on,
                    int stats_ms, uint64_t splash_at);

#endif
