/* A stream played over SRT (srt_play.c): its state, and its connection (srt_conn.c). */
#ifndef PLAYER_SRT_SESSION_H
#define PLAYER_SRT_SESSION_H

#include "common.h"
#include "srt_lib.h"
#include "srt_url.h"

struct output;
struct srt_rx;

struct srt_play {
    struct output *o;
    struct srt_rx *x;
    uint8_t *msg;
    struct srt_url u;
    const char *src;
    bool offer, audio_on;
    int stats_ms;
    int sock, lsock, eid, in_eid; /* in_eid: sockets in the epoll set */
    bool connected, warned, lsock_ready;
    uint64_t next_try, connect_at, last_fps, last_stats, stat_pictures, stat_bytes;
    struct srt_stats_head prev;
    int ret;
};

void srt_watch_sock(struct srt_play *p, int s);
void srt_listen_start(struct srt_play *p, uint64_t now);
void srt_call(struct srt_play *p, uint64_t now);
void srt_take_caller(struct srt_play *p);
bool srt_call_state(struct srt_play *p, uint64_t now);

#endif
