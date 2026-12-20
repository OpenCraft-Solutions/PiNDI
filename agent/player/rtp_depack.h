/* RTP H.264 depacketizing (RFC 6184) into access units. */
#ifndef PLAYER_RTP_DEPACK_H
#define PLAYER_RTP_DEPACK_H

#include "common.h"

/* Pictures put together from RTP packets, as Annex B. */
struct rtp_depack {
    uint8_t *buf, *au;   /* buf: headroom + picture + padding; au = buf + RTP_HEADROOM */
    size_t len;
    uint32_t ts, ssrc;
    uint16_t next_seq;
    bool seq_known, started, done;
    bool broken;         /* a packet of this picture is missing */
    bool resync;         /* something was lost: wait for a keyframe */
    bool fu;             /* in a fragmented NAL unit */
    bool key, has_ps;    /* the picture has an IDR slice; SPS and PPS */
    uint8_t sps[256], pps[256];
    size_t sps_len, pps_len;
    bool new_sps;        /* the SPS changed (size): checked by the caller */
    uint64_t lost;       /* packets */
};

enum { RTP_NONE, RTP_AU, RTP_AU_AGAIN }; /* AU_AGAIN: a picture is ready; pass the same packet again */

void depack_append(struct rtp_depack *dp, const uint8_t *a, size_t an, const uint8_t *b, size_t bn);
bool depack_finish(struct rtp_depack *dp);
void depack_restart(struct rtp_depack *dp);
int depack_packet(struct rtp_depack *dp, const uint8_t *p, size_t n);

#endif
