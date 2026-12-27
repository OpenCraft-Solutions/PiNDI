/* The overlay's plane: picking, adding and committing it. */
#ifndef PLAYER_OVERLAY_PLANE_H
#define PLAYER_OVERLAY_PLANE_H

#include "common.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct output;

bool ov_pick(struct output *o, bool show);
void ov_add(drmModeAtomicReq *req, struct output *o);
void ov_unpick(struct output *o);
void ov_flipped(struct output *o);
void ov_refused(struct output *o);
bool ov_commit(struct output *o, bool show);
const struct buf *ov_soft_pic(const struct output *o, bool picked, double *ar);

#endif
