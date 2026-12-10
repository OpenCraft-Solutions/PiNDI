/* Black pictures, sent while there is no signal. */
#ifndef SENDER_BLACK_H
#define SENDER_BLACK_H

#include "common.h"

struct input;

struct capbuf { void *start; size_t len; };

void send_black(struct input *in, NDIlib_send_instance_t send);

#endif
