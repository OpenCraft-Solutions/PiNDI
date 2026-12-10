/* A capture input's pictures and audio as pindi-sender publishes them in /run/pindi/in<n>.local. Keep in sync
 * with sender/local_feed.[ch]. */
#ifndef PLAYER_LOCAL_FEED_H
#define PLAYER_LOCAL_FEED_H

#include "common.h"

/* An output showing one of this device's inputs reads it from there: no NDI encoding and decoding on the same Pi
 * (a Pi 3 can't do both at 1080p60). */
#define LOCAL_MAGIC 0x4c444e50 /* "PNDL" */
#define LOCAL_SLOTS 4
#define LOCAL_AUDIO 32768
#define LOCAL_DATA 262144
enum { LOCAL_422P = 1, LOCAL_420P = 2 };

struct local_feed {
    uint32_t magic, version;
    char name[128];
    int32_t w, h, fps_n, fps_d;
    uint32_t fmt, slot_size;
    uint64_t seq;
    uint64_t slot_seq[LOCAL_SLOTS];
    int64_t slot_time[LOCAL_SLOTS];
    uint64_t writer_ms, reader_ms;
    uint64_t audio_wr;
    int16_t audio[LOCAL_AUDIO * 2];
};

#endif
