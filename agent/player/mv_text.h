/* The multiview's labels. */
#ifndef PLAYER_MV_TEXT_H
#define PLAYER_MV_TEXT_H

#include "common.h"

#include <ft2build.h>
#include FT_FREETYPE_H

struct mv_text;

void mv_text_make(FT_Face f, struct mv_text *t, const char *s, int px, int maxw);
void mv_text_draw(uint8_t *cv, const struct mv_text *t, int x, int y, int Y);

extern const uint8_t mv_red[3], mv_green[3], mv_grey[3];

#endif
