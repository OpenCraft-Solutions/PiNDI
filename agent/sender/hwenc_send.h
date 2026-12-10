/* Encoding pictures with the hardware encoder. */
#ifndef SENDER_HWENC_SEND_H
#define SENDER_HWENC_SEND_H

#include "common.h"

struct hwenc;
struct mode;

void hwenc_send(struct hwenc *e, NDIlib_send_instance_t send, const struct mode *m, const uint8_t *data,
                       size_t len, bool key, int64_t timecode);

#endif
