/* Pixel format conversions to UYVY, and full range to video range. */
#ifndef SENDER_PIXEL_H
#define SENDER_PIXEL_H

#include "common.h"

void yuyv_to_uyvy(const uint8_t *s, uint8_t *d, size_t bytes);
void yuv422p_to_uyvy(const uint8_t *y, const uint8_t *u, const uint8_t *v, uint8_t *d, int w);
void packed_to_422p(const uint8_t *s, uint8_t *y, uint8_t *u, uint8_t *v, int w, bool uyvy);
void full_to_video(uint8_t *p, size_t n, bool chroma);

#endif
