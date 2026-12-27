/* The list of sources on the screen while the TV remote changes source. */
#ifndef PLAYER_OSD_H
#define PLAYER_OSD_H

#include "common.h"

struct output;

/* Next / Previous chose names[cur * stride] of n names (dir: +1 next, -1 previous): show the list on output o. */
void osd_sources(struct output *o, const char *names, size_t stride, int n, int cur, int dir);

#endif
