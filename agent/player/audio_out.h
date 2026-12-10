/* ALSA sound output: opening and sizing a device. */
#ifndef PLAYER_AUDIO_OUT_H
#define PLAYER_AUDIO_OUT_H

#include "common.h"

struct output;

void audio_info(struct output *o, const char *fmt, ...);
void audio_close(struct output *o);
void audio_prefill(struct output *o);
bool audio_open(struct output *o, int rate);
void audio_grow(struct output *o);

#endif
