/* MPEG transport stream muxing. */
#ifndef SENDER_TS_MUX_H
#define SENDER_TS_MUX_H

#include "common.h"

struct srt_out;
struct ts_msg;

void ts_psi(struct srt_out *s);
void ts_pes(struct srt_out *s, struct ts_msg *m, uint16_t pid, uint8_t *cc, uint8_t sid, int64_t pts90,
                   int af_flags, int64_t pcr, const uint8_t *d, size_t n);
int64_t ts90(int64_t t100ns);

#endif
