/* Compressed sound decoding with libavcodec. */
#ifndef PLAYER_ADEC_H
#define PLAYER_ADEC_H

#include "common.h"

/* AAC (ADTS) through libavcodec, when it is there. */
struct adec { void *ctx, *pkt, *frm; bool tried; };

void adec_close(struct adec *a);
bool adec_open(struct adec *a);
int adec_decode(struct adec *a, uint8_t *p, size_t n, float *out, size_t cap, int *ch, int *rate);

#endif
