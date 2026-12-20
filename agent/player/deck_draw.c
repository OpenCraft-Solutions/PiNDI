/* Drawing keypad pictures. */
#include "deck_draw.h"
#include "deck.h"
#include "text.h"

uint32_t deck_px[DECK_MAX_PX * DECK_MAX_PX]; /* the picture being drawn (the keypad thread's) */

void deck_fill(uint32_t *px, int n, int x0, int y0, int x1, int y1, uint32_t rgb)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            px[y * n + x] = rgb;
}

void deck_frame(uint32_t *px, int n, int t, uint32_t rgb)
{
    deck_fill(px, n, 0, 0, n, t, rgb);
    deck_fill(px, n, 0, n - t, n, n, rgb);
    deck_fill(px, n, 0, 0, t, n, rgb);
    deck_fill(px, n, n - t, 0, n, n, rgb);
}

/* One line of text centred between x0 and x1, its middle at y; cut off if too wide. */
void deck_line(FT_Face f, uint32_t *px, int n, const char *s, int sz, int x0, int x1, int y, uint32_t rgb)
{
    FT_Set_Pixel_Sizes(f, 0, (FT_UInt)sz);
    int w = text_width_f(f, s), asc = (int)(f->size->metrics.ascender >> 6),
        h = asc - (int)(f->size->metrics.descender >> 6);
    int x = w <= x1 - x0 ? x0 + (x1 - x0 - w) / 2 : x0;
    draw_text_f(f, px, n, n, x, y - h / 2 + asc, s, rgb);
}

/* A label as large as fits (at most sz pixels) between x0 and x1 around y: on one line, else on two. */
void deck_label(FT_Face f, uint32_t *px, int n, const char *s, int sz, int x0, int x1, int y, uint32_t rgb)
{
    int min = DS(14) > 9 ? DS(14) : 9;
    for (int z = sz; z >= min; z -= 2) {
        FT_Set_Pixel_Sizes(f, 0, (FT_UInt)z);
        if (text_width_f(f, s) <= x1 - x0) {
            deck_line(f, px, n, s, z, x0, x1, y, rgb);
            return;
        }
    }
    /* Two lines, split at the space nearest the middle. */
    char a[64], b[64];
    int len = (int)strlen(s), cut = -1;
    for (int i = 0; i < len && i < (int)sizeof a - 1; i++)
        if (s[i] == ' ' && (cut < 0 || abs(i - len / 2) < abs(cut - len / 2)))
            cut = i;
    if (cut > 0) {
        snprintf(a, sizeof a, "%.*s", cut, s);
        snprintf(b, sizeof b, "%s", s + cut + 1);
        for (int z = sz * 3 / 4; z >= min * 3 / 4; z--) {
            FT_Set_Pixel_Sizes(f, 0, (FT_UInt)z);
            if (text_width_f(f, a) <= x1 - x0 && text_width_f(f, b) <= x1 - x0) {
                int h = (int)((f->size->metrics.ascender - f->size->metrics.descender) >> 6);
                deck_line(f, px, n, a, z, x0, x1, y - h / 2, rgb);
                deck_line(f, px, n, b, z, x0, x1, y + h / 2, rgb);
                return;
            }
        }
    }
    deck_line(f, px, n, s, min, x0, x1, y, rgb);
}
