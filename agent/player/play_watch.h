/* What RTP, SRT and local streams (rtp_play, srt_play, local_play) check while they play. */
#ifndef PLAYER_PLAY_WATCH_H
#define PLAYER_PLAY_WATCH_H

#include "common.h"

struct output;

struct play_watch {
    uint64_t *switch_seen;
    NDIlib_find_instance_t find; /* discovery, kept running for the web UI's source list (NULL: none) */
    uint64_t last_switch, last_sources;
};

bool play_watch(struct output *o, struct play_watch *w, uint64_t now, int *ret);
void play_no_audio(struct output *o, bool got, uint64_t start, uint64_t now);
void play_share(struct output *o, const char *from, const char *vid);
void play_lost(struct output *o, bool audio_on);

#endif
