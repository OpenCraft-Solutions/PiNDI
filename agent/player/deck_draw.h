/* Drawing keypad pictures. */
#ifndef PLAYER_DECK_DRAW_H
#define PLAYER_DECK_DRAW_H

#include "common.h"

#include <ft2build.h>
#include FT_FREETYPE_H

#include "deck.h"

/* ---- drawing: a picture n x n (n pixels a row), 0xRRGGBB. Sizes are given for 95 and scaled (DS). */

#define DS(v) ((v) * n / 95)

extern uint32_t deck_px[DECK_MAX_PX * DECK_MAX_PX];

void deck_fill(uint32_t *px, int n, int x0, int y0, int x1, int y1, uint32_t rgb);
void deck_frame(uint32_t *px, int n, int t, uint32_t rgb);
void deck_line(FT_Face f, uint32_t *px, int n, const char *s, int sz, int x0, int x1, int y, uint32_t rgb);
void deck_label(FT_Face f, uint32_t *px, int n, const char *s, int sz, int x0, int x1, int y, uint32_t rgb);

#endif
