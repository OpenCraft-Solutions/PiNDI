/* SRT URLs. */
#ifndef PLAYER_SRT_URL_H
#define PLAYER_SRT_URL_H

#include "common.h"

/* ------------------------------------------------------------------ H.264 over SRT */

/* An output whose stream is "srt://host:port" calls that SRT sender: another PiNDI's input sent as H.264
 * SRT, or OBS, ffmpeg, vMix, hardware encoders. "srt://:port" listens instead, for a sender to call this
 * device. ?passphrase=...&latency=<ms>&streamid=... as ffmpeg and VLC write them (latency: SRT's default
 * 120 ms; the larger of the two ends' counts). SRT sends lost packets again within the latency, so it
 * crosses Wi-Fi, routed networks and the internet; what still doesn't arrive in time is dropped, and the
 * picture then waits for the next keyframe. The stream is an MPEG transport stream: H.264 (no B-frames,
 * as live encoders send) decoded as for RTP, audio as SMPTE 302M PCM (PiNDI senders), or AAC with
 * libavcodec. A PiNDI sender's timestamps are its capture times (it says so in the SDT): the latency
 * figure. libsrt is loaded at run time. */

#define TS_PES_MAX 65536
#define SRT_ACAP 16384 /* audio frames per channel decoded at once: a whole 302M PES */
enum { SRTS_CONNECTED = 5, SRTO_RCVSYN = 2, SRTO_LATENCY = 23, SRTO_PASSPHRASE = 26, SRTO_CONNTIMEO = 36,
       SRTO_STREAMID = 46, SRT_EPOLL_IN = 1, SRT_EPOLL_ERR = 8 };

struct srt_url {
    bool listen;
    char host[128];
    int port;
    char passphrase[80];
    int latency; /* ms, -1: libsrt's default (120) */
    char streamid[128];
};

bool srt_parse(const char *s, struct srt_url *u, const char **err);

#endif
