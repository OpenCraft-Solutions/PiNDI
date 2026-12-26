/* SRT URLs. */
#ifndef SENDER_SRT_URL_H
#define SENDER_SRT_URL_H

#include "common.h"

/* ------------------------------------------------------------------ H.264 over SRT */

/* With PINDI_IN<n>_CODEC=srt the hardware encoder's H.264 and the audio go out as an MPEG transport
 * stream over SRT (Secure Reliable Transport): lost packets are sent again within the latency, so it
 * also crosses Wi-Fi, routed networks and the internet, optionally encrypted (AES, with a passphrase).
 * Any SRT receiver plays it: another PiNDI, VLC, ffmpeg, OBS, hardware decoders. PINDI_IN<n>_SRT_URL:
 *   srt://:9000              listener: receivers call this device on port 9000 (up to SRT_MAX_PEERS)
 *   srt://192.168.1.60:9000  caller: this device calls that receiver, and calls again when it drops
 * with ?passphrase=...&latency=<ms>&streamid=... as ffmpeg and VLC write them. The audio is 48 kHz
 * stereo PCM as SMPTE 302M (uncompressed, as over NDI and RTP). Timestamps are the capture times (UTC,
 * 90 kHz), and the service provider "PiNDI" (SDT) tells a PiNDI receiver so: its latency figure. The
 * encoder runs only while someone receives, and a new receiver gets a keyframe at once. libsrt is
 * loaded at run time. The video is muxed by the encoder thread, the audio by the audio thread: each
 * has its own message buffer and continuity counters; sending to the receivers is shared (mu). */
#define SRT_MAX_PEERS 8
#define TS_MSG 7                /* TS packets per SRT message: 1316 bytes, the live mode's payload */
#define TS_PID_PMT 0x1000
#define TS_PID_SDT 0x11
#define TS_PID_VIDEO 0x100
#define TS_PID_AUDIO 0x101
#define TS_PCR_DELAY 13500      /* the PCR runs 150 ms behind the capture clock: room for capture and encoding */
#define TS_AUDIO_MAX 960        /* frames per audio PES (20 ms) */
#define SRT_EAGAIN_MAJOR 6      /* SRT_EASYNCSND, SRT_ECONGEST...: the send buffer is full, nothing broke */
enum { SRTS_CONNECTED = 5, SRTO_SNDSYN = 1, SRTO_RCVSYN = 2, SRTO_LATENCY = 23, SRTO_PASSPHRASE = 26,
       SRTO_IPTOS = 30, SRTO_CONNTIMEO = 36, SRTO_STREAMID = 46, SRT_EPOLL_IN = 1, SRT_EPOLL_ERR = 8 };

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
