/* Playing received sound, kept in step with the picture. */
#ifndef PLAYER_AUDIO_PLAY_H
#define PLAYER_AUDIO_PLAY_H

#include "common.h"

struct output;

void audio_play(struct output *o, const NDIlib_audio_frame_v3_t *a);

#endif
