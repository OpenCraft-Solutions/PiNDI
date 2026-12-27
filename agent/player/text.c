/* Text drawn with FreeType. */
#include "text.h"

/* ------------------------------------------------------------------ text (main thread only) */

FT_Library ft;
FT_Face face;
bool font_ok;
bool splash_info = true; /* PINDI_SPLASH_INFO=0: plain splash, no IP/serial/status */

/* Next code point of UTF-8 text (stream and device names can be anything); bad bytes as U+FFFD. */
uint32_t utf8_next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    uint32_t c = *s++;
    int extra = c >= 0xF0 && c < 0xF8 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (c >= 0x80 && !extra) {
        *ps = (const char *)s;
        return 0xFFFD;
    }
    c &= extra ? 0x3F >> extra : 0x7F;
    for (int i = 0; i < extra; i++, s++) {
        if ((*s & 0xC0) != 0x80) {
            *ps = (const char *)s;
            return 0xFFFD;
        }
        c = c << 6 | (*s & 0x3F);
    }
    *ps = (const char *)s;
    return c;
}

/* Text in face f (each thread its own: FreeType is not thread safe), at its current size. */
int text_width_f(FT_Face f, const char *s)
{
    int w = 0;
    while (*s)
        if (!FT_Load_Char(f, utf8_next(&s), FT_LOAD_DEFAULT))
            w += f->glyph->advance.x >> 6;
    return w;
}

void draw_text_f(FT_Face f, uint32_t *px, int W, int H, int x, int base, const char *s, uint32_t rgb)
{
    while (*s) {
        if (FT_Load_Char(f, utf8_next(&s), FT_LOAD_RENDER))
            continue;
        FT_GlyphSlot g = f->glyph;
        int gx = x + g->bitmap_left, gy = base - g->bitmap_top;
        for (int r = 0; r < (int)g->bitmap.rows; r++) {
            int y = gy + r;
            if (y < 0 || y >= H)
                continue;
            const uint8_t *row = g->bitmap.buffer + r * g->bitmap.pitch;
            for (int c = 0; c < (int)g->bitmap.width; c++) {
                int xx = gx + c;
                unsigned a = row[c];
                if (!a || xx < 0 || xx >= W)
                    continue;
                uint32_t *d = &px[(size_t)y * W + xx], o = 0;
                for (int sh = 0; sh < 24; sh += 8)
                    o |= ((((*d >> sh) & 255) * (255 - a) + ((rgb >> sh) & 255) * a) / 255) << sh;
                *d = o;
            }
        }
        x += g->advance.x >> 6;
    }
}

int text_width(const char *s) { return text_width_f(face, s); }

void draw_text(uint32_t *px, int W, int H, int x, int base, const char *s, uint32_t rgb)
{
    draw_text_f(face, px, W, H, x, base, s, rgb);
}
