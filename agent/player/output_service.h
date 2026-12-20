/* The main thread's work for an output: flips, buffers, commits. */
#ifndef PLAYER_OUTPUT_SERVICE_H
#define PLAYER_OUTPUT_SERVICE_H

#include "common.h"

struct output;

void on_flip(int fd, unsigned seq, unsigned sec, unsigned usec, unsigned crtc, void *data);
void output_service(struct output *o);

#endif
