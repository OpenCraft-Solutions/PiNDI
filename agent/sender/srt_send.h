/* Sending H.264 and sound over SRT, in a transport stream. */
#ifndef SENDER_SRT_SEND_H
#define SENDER_SRT_SEND_H

#include "common.h"

struct srt_out;

void srt_send_video(struct srt_out *s, const uint8_t *data, size_t len, int64_t t, bool key);
void srt_send_audio(struct srt_out *s, const int16_t *smp, int n);

#endif
