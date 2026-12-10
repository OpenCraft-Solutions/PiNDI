/* The latency figure: glass-to-glass estimates, published. */
#ifndef PLAYER_LATENCY_H
#define PLAYER_LATENCY_H

#include "common.h"

struct output;

void latency_add(struct output *o, int64_t sent, uint64_t recv_us, uint64_t flip_us);
void latency_publish(struct output *o, uint64_t now);

#endif
