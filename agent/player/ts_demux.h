/* MPEG transport stream demuxing. */
#ifndef PLAYER_TS_DEMUX_H
#define PLAYER_TS_DEMUX_H

#include "common.h"

struct rtp_depack;

/* A transport stream (ISO 13818-1), as far as needed here: PAT, PMT and SDT; one H.264 and one audio
 * elementary stream. */
enum { TS_NONE, TS_VIDEO, TS_VIDEO_AGAIN, TS_AUDIO, TS_AUDIO_AGAIN }; /* AGAIN: pass the same packet again */
enum { TA_NONE, TA_S302M, TA_AAC, TA_OTHER };

struct ts_pes {
    int pid;            /* -1: none */
    uint8_t cc;
    bool cc_known;
    bool on;            /* in a PES packet */
    size_t want, got;   /* its payload bytes (want 0: until the next one starts) */
    int64_t pts;        /* 90 kHz, of the PES being put together; -1 = none */
};

struct ts_demux {
    int pmt_pid;
    struct ts_pes v, a;
    int video_type, audio_type; /* the PMT's stream_type; TA_ */
    char audio_name[24];
    bool pindi;                 /* the SDT names PiNDI as provider: PTS are capture times (UTC) */
    char service[64];
    uint8_t *abuf;              /* the audio PES being put together */
    size_t alen;
    int64_t done_pts;           /* the PTS of the PES just completed */
    uint64_t cc_errors;
    uint8_t part[188];          /* a packet split between messages */
    size_t part_n;
};

void ts_reset(struct ts_demux *t);
int ts_packet(struct ts_demux *t, struct rtp_depack *dp, const uint8_t *p);

#endif
