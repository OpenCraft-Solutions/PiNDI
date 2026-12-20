/* H.264 pictures received over RTP or SRT, to the decoder and the display. */
#ifndef PLAYER_H264_RX_H
#define PLAYER_H264_RX_H

#include "common.h"

#include "hwdec.h"
#include "rtp_depack.h"
#include "swdec.h"

struct output;

/* What an output receiving H.264 as RTP (or SRT) has open. */
struct h264_rx {
    int vfd, cfd, afd;       /* RTP: video, its RTCP, audio */
    struct rtp_depack dp;    /* the picture being put together */
    struct hwdec hw;
    struct swdec sw;
    bool hw_on, sw_on, hw_failed;
    bool chosen;             /* the decoder has been chosen (none if neither could be opened) */
    char dev[32];            /* the hardware decoder, "" = none found (yet) */
    int w, h;                /* from the SPS */
    int64_t sr_ntp;          /* RTP: last sender report: wall clock (100 ns UTC) at RTP time sr_rtp; 0 = none */
    uint32_t sr_rtp, sr_ssrc;
    uint64_t audio_ts;       /* RTP: audio timestamps, unwrapped */
    uint32_t audio_last;
    bool audio_known;
};

void h264_rx_close(struct output *o, struct h264_rx *r);
bool h264_picture(struct output *o, struct h264_rx *r, const char *kind, const char *tag, const char *src,
                         const char *from, char *vid, size_t vidn, int64_t sent, uint64_t recv_us, bool *shown);

#endif
