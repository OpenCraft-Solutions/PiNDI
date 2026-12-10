/* The keypad's side screens: device statistics. */
#ifndef PLAYER_DECK_SIDE_H
#define PLAYER_DECK_SIDE_H

#include "common.h"

#include <ft2build.h>
#include FT_FREETYPE_H

/* ---- side screens: the device's state */

#define DECK_SIDE_STATS 3

struct deck_side {
    char title[16], value[24], sub[32];
    int level; /* 0 fine, 1 getting high, 2 too high */
    int bar;   /* 0-100: a bar along the bottom (-1: none) */
};

void deck_side_stats(struct deck_side side[DECK_SIDE_STATS], uint64_t now);
void deck_draw_side(FT_Face f, uint32_t *px, int n, const struct deck_side *t);

#endif
