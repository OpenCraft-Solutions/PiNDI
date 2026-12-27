/* Turning outputs on and off. */
#ifndef PLAYER_OUTPUT_POWER_H
#define PLAYER_OUTPUT_POWER_H

#include "common.h"

struct output;

void pool_free(struct output *o);
void output_disable(struct output *o);
void output_off(struct output *o);
bool output_enable(struct output *o);

#endif
