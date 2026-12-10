/* The overlay for NDI PROGRAM: taken and blended. */
#ifndef PLAYER_OVERLAY_BLEND_H
#define PLAYER_OVERLAY_BLEND_H

#include "common.h"

struct mv_view;

bool mv_ovl_take(const NDIlib_video_frame_v2_t *v, uint8_t *gy, uint8_t *ga, int gw, int gh);
void mv_ovl_blend(uint8_t *cv, const struct mv_view *vw, const uint8_t *gy, const uint8_t *ga);

#endif
