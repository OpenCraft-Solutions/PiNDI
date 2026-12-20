/* SMPTE 302M (AES3) sound in transport streams. */
#ifndef PLAYER_S302M_H
#define PLAYER_S302M_H

#include "common.h"

int s302m_decode(const uint8_t *p, size_t n, float *out, size_t cap, int *ch);

#endif
