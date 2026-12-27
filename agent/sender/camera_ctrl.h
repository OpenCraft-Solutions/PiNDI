/* USB camera controls: anti-flicker and shutter. */
#ifndef SENDER_CAMERA_CTRL_H
#define SENDER_CAMERA_CTRL_H

#include "common.h"

struct input;

void camera_flicker(struct input *in, int fd);

#endif
