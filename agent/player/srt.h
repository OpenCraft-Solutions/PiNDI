/* Receiving a stream over SRT. */
#ifndef PLAYER_SRT_H
#define PLAYER_SRT_H

#include "common.h"

struct output;

bool srt_probe(struct output *o);

/* srt_play.c */
int srt_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on, int stats_ms,
             uint64_t splash_at, const char *url, const char *shown, bool offer);

#endif
