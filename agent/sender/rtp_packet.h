/* RTP packets, RTCP sender reports and the SDP file. */
#ifndef SENDER_RTP_PACKET_H
#define SENDER_RTP_PACKET_H

#include "common.h"

struct rtp_out;
struct rtp_stream;

void rtp_packet(struct rtp_out *r, struct rtp_stream *s, int port_add, int pt, bool marker, uint32_t ts,
                       const void *p1, size_t n1, const void *p2, size_t n2);
void rtcp_sr(struct rtp_out *r, struct rtp_stream *s, int port_add, int64_t t, uint32_t ts);
void rtp_write_sdp(struct rtp_out *r);

#endif
