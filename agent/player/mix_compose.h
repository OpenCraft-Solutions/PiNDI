/* The mixer's pictures: composed for NDI and the multiview. */
#ifndef PLAYER_MIX_COMPOSE_H
#define PLAYER_MIX_COMPOSE_H

#include "common.h"

#include <ft2build.h>
#include FT_FREETYPE_H

struct output;
struct mv_view;
struct ndi_out;

bool mv_take(struct mv_view *vw, const NDIlib_video_frame_v2_t *v);
bool mix_uniform(const NDIlib_video_frame_v2_t *v, uint8_t *buf, NDIlib_video_frame_v2_t *out);
void mix_ndi_video(struct ndi_out *o, struct output **os, int n_os, const NDIlib_video_frame_v2_t *v, uint8_t *uyvy,
                   const uint8_t *oy, const uint8_t *oa, uint64_t us, bool force, uint64_t now);
void mv_compose(uint8_t *cv, struct mv_view *vw, FT_Face f, bool big, const char *label, const char *note,
                       const uint8_t *border);

#endif
