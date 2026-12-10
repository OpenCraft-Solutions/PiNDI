/* The splash screen: its text and the Identify picture. */
#include "splash.h"
#include "device.h"
#include "output.h"
#include "text.h"

#include <ft2build.h>
#include FT_FREETYPE_H

/* Identify: the first line very large, the others large, centred on a darkened band. */
static void draw_identify(struct output *o)
{
    char text[sizeof o->ident], *lines[6];
    int n = 0;
    snprintf(text, sizeof text, "%s", o->ident);
    for (char *p = strtok(text, "\n"); p && n < 6; p = strtok(NULL, "\n"))
        lines[n++] = p;
    if (!n)
        return;
    int big = o->H / 7, small = o->H / 18, gap = small / 2;
    int total = big + (n - 1) * (small + gap) + gap * 2;
    int top = (o->H - total) / 2;
    for (int y = top - gap; y < top + total + gap && y < o->H; y++)
        for (int x = 0; y >= 0 && x < o->W; x++) {
            uint32_t *d = &o->comp[(size_t)y * o->W + x];
            *d = (*d >> 2) & 0x3F3F3F; /* a quarter of the brightness */
        }
    int base = top + gap;
    for (int i = 0; i < n; i++) {
        int px = i ? small : big;
        FT_Set_Pixel_Sizes(face, 0, px);
        base += i ? small + gap : big;
        int w = text_width(lines[i]);
        int x = (o->W - w) / 2;
        draw_text(o->comp, o->W, o->H, x + px / 24 + 1, base + px / 24 + 1, lines[i], 0x000000);
        draw_text(o->comp, o->W, o->H, x, base, lines[i], i ? 0xE0E0E0 : 0x2BB3A3);
    }
}

void splash_update_text(struct output *o, const char *ip, bool force)
{
    char msg[192];
    pthread_mutex_lock(&o->lock);
    snprintf(msg, sizeof msg, "%s", o->splash_msg);
    int hold = o->hold;
    pthread_mutex_unlock(&o->lock);
    if (o->identify)
        snprintf(msg, sizeof msg, "%s", "");
    if (!o->active || (!force && !strcmp(ip, o->shown_ip) && !strcmp(msg, o->shown_msg) && hold == o->shown_hold))
        return;
    snprintf(o->shown_ip, sizeof o->shown_ip, "%s", ip);
    snprintf(o->shown_msg, sizeof o->shown_msg, "%s", msg);
    o->shown_hold = hold;
    bool black = hold == HOLD_BLANK && !o->identify; /* the remote's Blank: the splash buffer is all black */
    if (black)
        memset(o->comp, 0, (size_t)o->W * o->H * 4);
    else
        memcpy(o->comp, o->base, (size_t)o->W * o->H * 4);

    if (font_ok && splash_info && !black) {
        /* Font size: the smaller of 2% of the screen height and 16pt. */
        int px = (int)lround(o->H * 0.02);
        if (px > FONT_PT_PX) px = FONT_PT_PX;
        if (px < 8) px = 8;
        FT_Set_Pixel_Sizes(face, 0, px);
        int margin = px;
        int base = o->H - margin + (int)(face->size->metrics.descender >> 6);
        int shadow = px >= 16 ? 2 : 1;
        char left[96], right[96];
        snprintf(left, sizeof left, "IP: %s", ip);
        snprintf(right, sizeof right, "Serial: %s", serial);
        int rx = o->W - margin - text_width(right);
        draw_text(o->comp, o->W, o->H, margin + shadow, base + shadow, left, 0x000000);
        draw_text(o->comp, o->W, o->H, rx + shadow, base + shadow, right, 0x000000);
        draw_text(o->comp, o->W, o->H, margin, base, left, 0xD0D0D0);
        draw_text(o->comp, o->W, o->H, rx, base, right, 0xD0D0D0);
        if (*msg) {
            /* Status centred one line above, so it never runs into the IP or serial. */
            int line = (int)(face->size->metrics.height >> 6);
            int mx = (o->W - text_width(msg)) / 2;
            if (mx < margin)
                mx = margin;
            draw_text(o->comp, o->W, o->H, mx + shadow, base - line + shadow, msg, 0x000000);
            draw_text(o->comp, o->W, o->H, mx, base - line, msg, 0xD0D0D0);
        }
    }
    if (font_ok && o->identify)
        draw_identify(o);
    for (int y = 0; y < o->H; y++)
        memcpy(o->splash.map + (size_t)y * o->splash.pitch, o->comp + (size_t)y * o->W, (size_t)o->W * 4);
}
