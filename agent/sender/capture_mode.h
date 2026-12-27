/* Capture modes: choosing the format, size and rate. */
#ifndef SENDER_CAPTURE_MODE_H
#define SENDER_CAPTURE_MODE_H

#include "common.h"

/* ------------------------------------------------------------------ capture modes */

struct mode { uint32_t fourcc; int w, h; double fps; uint32_t num, den; int bpl; /* bytes per raw line */ };

bool choose_mode(int fd, const char *want, struct mode *out);

#endif
