/* Text drawn with FreeType. */
#ifndef PLAYER_TEXT_H
#define PLAYER_TEXT_H

#include "common.h"

#include <ft2build.h>
#include FT_FREETYPE_H

extern FT_Library ft;
extern FT_Face face;
extern bool font_ok;
extern bool splash_info;

uint32_t utf8_next(const char **ps);
int text_width_f(FT_Face f, const char *s);
void draw_text_f(FT_Face f, uint32_t *px, int W, int H, int x, int base, const char *s, uint32_t rgb);
int text_width(const char *s);
void draw_text(uint32_t *px, int W, int H, int x, int base, const char *s, uint32_t rgb);

#endif
