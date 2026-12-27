/* ALSA capture devices: finding and opening them; audio levels. */
#ifndef SENDER_AUDIO_DEV_H
#define SENDER_AUDIO_DEV_H

#include "common.h"

#include <alsa/asoundlib.h>

struct input;

int audio_card_for(const char *video_dev, bool *i2s);

#define AUDIO_PERIOD 960 /* 20 ms */

int audio_params(snd_pcm_t *pcm);
void levels_append(struct input *in, int peak, double rms);
void audio_out(struct input *in, const int16_t *s, int n);

#endif
