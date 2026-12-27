/* The hardware decoder's capture (picture) side. */
#ifndef PLAYER_HWDEC_CAPTURE_H
#define PLAYER_HWDEC_CAPTURE_H

#include "common.h"

struct hwdec;
struct output;

bool hwdec_cap_start(struct output *o, struct hwdec *d);
void hwdec_refill(struct output *o, struct hwdec *d);

#endif
