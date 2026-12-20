/* Deflicker: a worker's turn, in picture order. */
#ifndef SENDER_DF_TURN_H
#define SENDER_DF_TURN_H

#include "common.h"

struct worker;

void df_turn(struct worker *wk, const uint16_t *mean);

#endif
