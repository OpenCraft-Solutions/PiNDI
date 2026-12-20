/* Web preview thumbnails. */
#ifndef SENDER_THUMB_H
#define SENDER_THUMB_H

#include "common.h"

struct input;
struct mode;

bool thumb_due(struct input *in);
void thumb_unlink(int n);
void thumb_frame(struct input *in, const struct mode *m, const uint8_t *src, size_t len);

#endif
