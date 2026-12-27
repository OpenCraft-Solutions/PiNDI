/* NDI|HX: encoding and sending a picture. */
#ifndef SENDER_HX_STEP_H
#define SENDER_HX_STEP_H

#include "common.h"

struct pipeline;

void hx_step(struct pipeline *pl, int i, int wait_ms);

#endif
