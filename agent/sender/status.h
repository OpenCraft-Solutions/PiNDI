/* An input's status file. */
#ifndef SENDER_STATUS_H
#define SENDER_STATUS_H

#include "common.h"

struct input;

void set_picture_status(struct input *in, const char *df);
int64_t capture_time(const struct timeval *tv);
void set_audio_status(struct input *in, const char *s);
void status(struct input *in, const char *state, const char *mode, double fps, double cam_fps, int damaged);

#endif
