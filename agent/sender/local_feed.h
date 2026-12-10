/* Shared memory for pindi-player: an input's pictures and sound for this device's own outputs. */
#ifndef SENDER_LOCAL_FEED_H
#define SENDER_LOCAL_FEED_H

#include "common.h"

struct input;

#define LOCAL_SLOTS 4
#define LOCAL_AUDIO 32768      /* audio ring: frames of 48 kHz stereo */

enum { LOCAL_422P = 1, LOCAL_420P = 2 };

struct local_feed {
    uint32_t magic, version;
    char name[128];
    int32_t w, h, fps_n, fps_d;
    uint32_t fmt, slot_size;
    uint64_t seq; /* newest frame, 0 = none yet */
    uint64_t slot_seq[LOCAL_SLOTS];
    int64_t slot_time[LOCAL_SLOTS];  /* capture time, 100 ns since 1970 (as NDI timestamps) */
    uint64_t writer_ms, reader_ms;   /* CLOCK_MONOTONIC heartbeats */
    uint64_t audio_wr;               /* audio frames written so far */
    int16_t audio[LOCAL_AUDIO * 2];
};

#define LOAD(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define STORE(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)

bool local_wanted(struct local_feed *lf);
bool local_setup(struct input *in, int w, int h, uint32_t fmt, int fps_n, int fps_d);

#endif
