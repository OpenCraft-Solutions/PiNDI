/* This device's own capture inputs, read from the sender's shared memory. */
#ifndef PLAYER_LOCAL_INPUT_H
#define PLAYER_LOCAL_INPUT_H

#include "common.h"

struct output;

#define LOAD(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define STORE(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)

bool local_find(struct output *o, char *path, size_t n);

/* local_play.c */
int local_play(struct output *o, const char *path, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on,
               int stats_ms);

#endif
