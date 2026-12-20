/* The multiview's labels. */
#include "mv_text.h"
#include "multiview.h"
#include "text.h"

/* Coverage mask of text s at px pixels, at most maxw wide (cut off); kept while s and px stay the same. */
void mv_text_make(FT_Face f, struct mv_text *t, const char *s, int px, int maxw)
{
    if (t->a && t->px == px && !strcmp(t->s, s))
        return;
    free(t->a);
    memset(t, 0, sizeof *t);
    snprintf(t->s, sizeof t->s, "%s", s);
    t->px = px;
    if (!f || !*s)
        return;
    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)px);
    t->base = (int)(f->size->metrics.ascender >> 6);
    t->h = t->base - (int)(f->size->metrics.descender >> 6);
    int w = 0;
    for (const char *p = s; *p;)
        if (!FT_Load_Char(f, utf8_next(&p), FT_LOAD_DEFAULT))
            w += (int)(f->glyph->advance.x >> 6);
    t->w = (w < maxw ? w : maxw) & ~1;
    if (t->w <= 0 || t->h <= 0 || !(t->a = calloc((size_t)t->w * t->h, 1)))
        return;
    int x = 0;
    for (const char *p = s; *p && x < t->w;) {
        if (FT_Load_Char(f, utf8_next(&p), FT_LOAD_RENDER))
            continue;
        FT_GlyphSlot g = f->glyph;
        for (int r = 0; r < (int)g->bitmap.rows; r++) {
            int y = t->base - g->bitmap_top + r;
            if (y < 0 || y >= t->h)
                continue;
            for (int c = 0; c < (int)g->bitmap.width; c++) {
                int xx = x + g->bitmap_left + c;
                uint8_t a = g->bitmap.buffer[r * g->bitmap.pitch + c];
                if (xx >= 0 && xx < t->w && a > t->a[(size_t)y * t->w + xx])
                    t->a[(size_t)y * t->w + xx] = a;
            }
        }
        x += (int)(g->advance.x >> 6);
    }
}

/* Text onto the canvas at (x, y) (top left), in brightness Y, without colour. */
void mv_text_draw(uint8_t *cv, const struct mv_text *t, int x, int y, int Y)
{
    if (!t->a)
        return;
    x &= ~1;
    for (int r = 0; r < t->h; r++) {
        if (y + r < 0 || y + r >= MV_H)
            continue;
        uint8_t *row = cv + (size_t)(y + r) * MV_W * 2;
        const uint8_t *m = t->a + (size_t)r * t->w;
        for (int c = 0; c + 1 < t->w && x + c + 1 < MV_W; c += 2) {
            int a0 = m[c], a1 = m[c + 1], am = (a0 + a1) / 2;
            if (!a0 && !a1)
                continue;
            uint8_t *p = row + (size_t)(x + c) * 2;
            p[1] = (uint8_t)(p[1] + (Y - p[1]) * a0 / 255);
            p[3] = (uint8_t)(p[3] + (Y - p[3]) * a1 / 255);
            p[0] = (uint8_t)(p[0] + (128 - p[0]) * am / 255);
            p[2] = (uint8_t)(p[2] + (128 - p[2]) * am / 255);
        }
    }
}

/* Video range YUV of the tally colours (BT.709). */
const uint8_t mv_red[3] = { 63, 102, 240 }, mv_green[3] = { 173, 42, 26 }, mv_grey[3] = { 60, 128, 128 };
