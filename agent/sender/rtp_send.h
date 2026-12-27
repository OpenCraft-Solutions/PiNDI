/* Sending H.264 and L16 sound over RTP. */
#ifndef SENDER_RTP_SEND_H
#define SENDER_RTP_SEND_H

#include "common.h"

struct rtp_out;

bool annexb_next(const uint8_t *d, size_t len, size_t *at, const uint8_t **nal, size_t *nlen);
void rtp_send_video(struct rtp_out *r, const uint8_t *data, size_t len, int64_t t);
void rtp_send_audio(struct rtp_out *r, const int16_t *s, int n);

#endif
