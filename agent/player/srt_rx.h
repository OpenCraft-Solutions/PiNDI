/* An SRT stream received: its sound, pictures and messages. */
#ifndef PLAYER_SRT_RX_H
#define PLAYER_SRT_RX_H

#include "common.h"

#include "adec.h"
#include "h264_rx.h"
#include "ts_demux.h"

struct output;

/* What an output receiving SRT has. */
struct srt_rx {
    struct output *o;
    struct h264_rx r;
    struct ts_demux t;
    struct adec aac;
    const char *src;
    char from[64], vid[64];
    bool audio_on, got, audio_said;
    uint64_t start, last_video, pictures, fps_pictures, splash_at;
    float *abuf;
    int64_t a_pts, a_last; /* audio PTS, unwrapped */
    bool a_known;
};

void srt_message(struct srt_rx *x, const uint8_t *m, size_t n, uint64_t recv_us, uint64_t now);

#endif
