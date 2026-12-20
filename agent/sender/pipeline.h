/* The decode pipeline: workers and their order. */
#ifndef SENDER_PIPELINE_H
#define SENDER_PIPELINE_H

#include "common.h"

#include <turbojpeg.h>

#include "capture_mode.h"
#include "deflicker.h"
#include "hwenc.h"
#include "ndi_frames.h"
#include "srt_lib.h"

struct deflicker;
struct input;

struct pipeline;
struct worker {
    struct pipeline *pl;
    pthread_t thr;
    bool busy, ndi, local;
    uint64_t seq;
    uint8_t *src;
    size_t len, cap;
    int64_t time;
    bool dark;  /* the decoded picture is black */
    tjhandle tj;
    double warn_rate; /* share of recent frames the JPEG decoder warned about */
    uint8_t *planes;  /* planar picture when there is no shared memory */
    uint16_t df_mean[DF_NB]; /* deflicker: this frame's block brightness */
    uint16_t df_gain[DF_NB]; /* ... and the gains (/256) that even it out */
    bool df_on;              /* some gain isn't 1: apply them */
};

struct pipeline {
    struct input *in;
    NDIlib_send_instance_t send;
    struct mode m;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool quit;
    uint64_t next; /* next frame number to publish */
    int nw;
    struct worker w[MAX_WORKERS];
    uint8_t *out[NOUT];
    int ostate[NOUT];
    int pending; /* out[] index waiting for the encoder, -1 = none */
    int64_t out_time[NOUT]; /* capture time of the picture in out[] (100 ns UTC: NDI timecode) */
    int64_t black_since;    /* capture time the picture went black (mu), 0 = it isn't */
    bool flush;  /* ndi_wait_idle: make NDI let go of the last frame */
    NDIlib_video_frame_v2_t pframe;
    pthread_t ndi_thr;
    int frames, damaged, ndi_sent; /* published / skipped / sent over NDI since the last status (mu) */
    bool hx;          /* H.264 through enc (NDI|HX, RTP or SRT); out[] are its input buffers */
    bool rtp;         /* the H.264 goes out as RTP (in->r), not to NDI */
    bool srt;         /* the H.264 goes out over SRT (in->s), not to NDI */
    struct hwenc enc;
    int out_stride;   /* bytes per UYVY line in out[] */
    struct deflicker *df; /* PINDI_IN<n>_DEFLICKER, NULL = off */
    uint64_t df_next; /* next frame number to take its deflicker turn (mu) */
    int ndi_conns;    /* NDI receivers at the last check (mu): none, and the offer's decoders get it alone */
    /* The offer (in->offer) for an input that sends SpeedHQ: a second encoder, used by ndi_thread only. */
    struct hwenc alt;
    bool alt_on;            /* open: PiNDI decoders take it, or did until a moment ago */
    bool alt_busy[NOUT];    /* its input buffers in the encoder */
    int alt_div;            /* every alt_div-th frame is encoded (the encoder manages about 1080p30) */
    uint64_t alt_n, alt_last_ms, alt_retry_ms;
    int alt_sent;           /* frames sent since the last status (mu) */
};

#endif
