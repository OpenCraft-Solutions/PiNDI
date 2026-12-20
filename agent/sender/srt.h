/* SRT outputs: listening or calling, the connection thread, status. */
#ifndef SENDER_SRT_H
#define SENDER_SRT_H

#include "common.h"

struct srt_out;

bool srt_open(struct srt_out *s, int n, const char *url, const char *name, bool audio);
void srt_close(struct srt_out *s);
void srt_status(struct srt_out *s, char *buf, size_t n, double fps);

#endif
