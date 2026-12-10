/* H.264 over RTP: destinations and sockets. */
#ifndef SENDER_RTP_OUT_H
#define SENDER_RTP_OUT_H

#include "common.h"

/* ------------------------------------------------------------------ H.264 over RTP */

/* With PINDI_IN<n>_CODEC=rtp the hardware encoder's H.264 is sent as RTP (RFC 6184) to
 * PINDI_IN<n>_RTP_DEST (ip:port, unicast or multicast) instead of over NDI: no NDI Advanced SDK
 * licence, and any RTP receiver shows it (another PiNDI, or VLC, ffmpeg, OBS... with the SDP file
 * /run/pindi/in<n>.sdp). The audio goes to port + 2 as 48 kHz stereo L16; RTCP sender reports on
 * port + 1 and + 3 tie both to the wall clock, for lip sync and the receiver's latency figure.
 * The video is sent from the encoder thread, the audio from the audio thread: each stream has
 * one writer. */
#define RTP_PAYLOAD 1400       /* bytes per packet: under the Ethernet MTU, with room for VLAN/VPN headers */
#define RTP_PT_VIDEO 96
#define RTP_PT_AUDIO 97
#define RTP_AUDIO_FRAMES 240   /* 5 ms of stereo L16 per packet (960 bytes) */

struct rtp_stream {
    uint16_t seq;
    uint32_t ssrc, ts_base;
    uint32_t packets, octets; /* for the sender reports */
    uint64_t sr_ms;           /* last sender report (monotonic) */
    uint32_t last_ts;         /* audio: the timestamp after the last packet, and when it was sent */
    int64_t last_100ns;
};

struct rtp_out {
    int fd;
    struct sockaddr_in dst;
    char dest[64];            /* "ip:port", as configured */
    bool multicast;
    struct rtp_stream v, a;
    uint64_t samples;         /* audio frames sent */
    uint8_t sps[128], pps[64];
    size_t sps_len, pps_len;
    char sdp_path[64], name[128];
    bool audio;               /* the SDP announces audio */
    double fps;
};

int64_t now_100ns(void);
bool rtp_open(struct rtp_out *r, int n, const char *dest, const char *name, bool audio, double fps);
void rtp_close(struct rtp_out *r);
void rtp_sendv(struct rtp_out *r, int port_add, struct iovec *iov, int niov);
void put32(uint8_t *p, uint32_t v);

#endif
