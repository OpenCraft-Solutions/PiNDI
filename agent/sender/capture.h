/* Capturing from a device: the capture loop. */
#ifndef SENDER_CAPTURE_H
#define SENDER_CAPTURE_H

#include "common.h"

struct input;

void run_device(struct input *in, NDIlib_send_instance_t send);

#endif
