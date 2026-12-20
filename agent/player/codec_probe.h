/* Finding which codec a source sends. */
#ifndef PLAYER_CODEC_PROBE_H
#define PLAYER_CODEC_PROBE_H

#include "common.h"

struct output;

bool codec_is_h264(uint32_t cc);
bool codec_probe_start(struct output *o, NDIlib_recv_bandwidth_e bandwidth, const char *name,
                              const char *url, uint64_t min_gap_ms);

#endif
