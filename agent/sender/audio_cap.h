/* An input's audio thread (audio.c): one sound card's capture, and its steps (audio_card.c, audio_clock.c,
 * audio_report.c). */
#ifndef SENDER_AUDIO_CAP_H
#define SENDER_AUDIO_CAP_H

#include "common.h"
#include "audio_dev.h"

struct input;

struct audio_cap {
    struct input *in;
    snd_pcm_t *pcm;
    bool i2s; /* the HDMI bridge's I2S sound card */
    char src[64], st[256];
    int16_t *buf;
    int16_t stretched[(AUDIO_PERIOD + 1) * 2];
    /* NDI's synthesized timecodes count samples, but the card's audio clock is not the Pi's: a
     * card running a little fast or slow, or audio lost to an overrun, leaves the audio drifting
     * from real time (and the video) until receivers drop it for a few seconds to resync. So the
     * samples sent are kept in step with the Pi's clock: a read stretched by one sample either
     * way for drift, silence for audio that was lost. */
    int warm, xruns, log_xruns;
    uint64_t t_start, t_stat, t_log, sent;
    int64_t adjusted, log_lost; /* samples added (+) or removed (-) for drift; filled with silence */
    double base, drift;
    uint64_t quiet; /* frames of silence from the card in a row (logged from 500 ms) */
    int lv_peak, lv_n;
    double lv_sum;
};

/* audio_card.c */
bool audio_cap_open(struct audio_cap *a, bool *logged_none, bool i2s_idle);

/* audio_clock.c */
uint64_t audio_cap_send(struct audio_cap *a, int r);

/* audio_report.c */
void audio_cap_levels(struct audio_cap *a, int r);
void audio_cap_report(struct audio_cap *a, uint64_t now);

#endif
