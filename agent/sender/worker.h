/* Decode workers: a captured frame to a picture. */
#ifndef SENDER_WORKER_H
#define SENDER_WORKER_H

#include "common.h"

struct pipeline;

void *worker_thread(void *arg);
void pipeline_drain(struct pipeline *pl, uint64_t next_seq);

#endif
