/* The pipeline's NDI frames: how many, and their states. */
#ifndef SENDER_NDI_FRAMES_H
#define SENDER_NDI_FRAMES_H

#include "common.h"

/* Decoding runs in worker threads: one MJPEG decoder thread manages about 30 fps at 1080p on a
 * Pi 3, two take turns for 60 (three with NDI|HX, whose encoding needs no CPU: decoding plus the
 * conversion for the encoder take ~50 ms a frame). Frame s goes to worker s % nw; results are published (shared memory,
 * NDI) strictly in order. NDI encoding has its own thread: SpeedHQ at 1080p takes ~50 ms a frame on
 * a Pi 3, so it sends the newest finished frame whenever it is free and the others skip NDI. That
 * way the encoder never holds up this device's own display. NDI frames: NOUT buffers, each free,
 * being filled by a worker, pending (the newest, waiting for the encoder) or being sent. */
#define MAX_WORKERS 3
#define NOUT 4
enum { O_FREE, O_FILLING, O_PENDING, O_SENDING };

#endif
