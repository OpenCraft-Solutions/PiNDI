/* H.264 SPS parsing: the picture size. */
#ifndef PLAYER_H264_SPS_H
#define PLAYER_H264_SPS_H

#include "common.h"

bool sps_size(const uint8_t *nal, size_t len, int *w, int *h);

#endif
