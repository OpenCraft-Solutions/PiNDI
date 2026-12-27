/* Display modes: choosing one, and publishing the list. */
#ifndef PLAYER_MODES_H
#define PLAYER_MODES_H

#include "common.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

struct output;

void modes_publish(struct output *o, drmModeConnector *c);
bool pick_mode(struct output *o, drmModeConnector *c, drmModeModeInfo *out);

#endif
