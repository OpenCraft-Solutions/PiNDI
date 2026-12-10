/* The NDI send thread. */
#ifndef SENDER_NDI_SEND_H
#define SENDER_NDI_SEND_H

#include "common.h"

struct pipeline;

void *ndi_thread(void *arg);
void ndi_wait_idle(struct pipeline *pl);

#endif
