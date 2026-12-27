/* The overlay receiver: an output's overlay stream on its own plane. */
#ifndef PLAYER_OVERLAY_RX_H
#define PLAYER_OVERLAY_RX_H

#include "common.h"

struct output;

void ov_status(struct output *o, const char *state, const char *src, const char *video);

extern struct output *mix_ovl_out;

void *ov_thread(void *arg);

#endif
