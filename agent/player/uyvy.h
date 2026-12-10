/* UYVY pictures: filling, shading, scaling. */
#ifndef PLAYER_UYVY_H
#define PLAYER_UYVY_H

#include "common.h"

void uyvy_fill(uint8_t *d, int stride, int x, int y, int w, int h, int Y, int U, int V);
void uyvy_shade(uint8_t *d, int stride, int x, int y, int w, int h);
void uyvy_scale(const uint8_t *s, int sw, int sh, int ss, uint8_t *d, int dw, int dh, int ds);
void rgb_scale(const uint8_t *s, int sw, int sh, int ss, bool bgr, uint8_t *d, int dw, int dh, int ds);

#endif
