/* Drawing the multiview: the newest pictures into the views, the changed views onto the canvas, the canvas out. */
#include "mv_state.h"
#include "frame.h"
#include "mix_compose.h"
#include "mix_rx.h"
#include "mix_sources.h"
#include "mv_text.h"
#include "ndi_out.h"
#include "pacing.h"
#include "uyvy.h"

/* The newest pictures into the views: the large ones at every tick, the small ones at thumb_fps (half a
 * tick early, so 15 is every other tick). */
void mv_take_pictures(struct mv *s, uint64_t now)
{
    bool tiles_due = now >= s->next_tiles;
    if (tiles_due)
        s->next_tiles = now + 1000 / mix_thumb_fps() - 1000 / MV_FPS / 2;
    for (int k = 0; k < MIX_SRC; k++) {
        struct mv_rx *r = &s->rx[k];
        if (!r->held)
            continue;
        if (tiles_due && r->new_tile) {
            r->new_tile = false;
            if (mv_take(&s->vw[2 + k], &r->last) && r->lvl != MS_LIVE) {
                r->lvl = MS_LIVE;
                mix_source_state(false, k + 1, MS_LIVE, NULL);
            }
        }
    }
    for (int b = 0; b < 2; b++) {
        unsigned seq = __atomic_load_n(&mix.big_seq[b], __ATOMIC_ACQUIRE);
        if (seq == s->big_seq[b])
            continue;
        pthread_mutex_lock(&mix.big_lock);
        s->big_seq[b] = mix.big_seq[b];
        memcpy(s->vw[b].px, mix.big[b], (size_t)MIX_BIG_W * MIX_BIG_H * 2);
        pthread_mutex_unlock(&mix.big_lock);
        s->vw[b].has = s->vw[b].dirty = true;
    }
}

/* Whether (x, y) is on the padlock, drawn in a square of 1 x 1. */
static bool mv_on_padlock(double x, double y)
{
    double dx = fabs(x - 0.5);
    if (y >= 0.44) { /* the body, its keyhole left out */
        bool hole = hypot(dx, y - 0.64) < 0.075 || (dx < 0.035 && y > 0.64 && y < 0.82);
        return dx < 0.34 && y < 0.94 && !hole;
    }
    double r = y < 0.36 ? hypot(dx, y - 0.36) : dx; /* the shackle: half a ring on two legs */
    return r > 0.16 && r < 0.26;
}

/* The canvas cv as it is shown while the controls are locked, into d: under a dark grey mask, the pictures still to be
 * seen through it, with a big padlock in the middle. */
#define LOCK_PX 320
static void mv_lock_screen(const uint8_t *cv, uint8_t *d)
{
    static uint8_t cover[LOCK_PX * LOCK_PX];
    static bool made;
    if (!made) { /* how much of each pixel the padlock covers, of 16 points: smooth edges */
        for (int i = 0; i < LOCK_PX * LOCK_PX * 16; i++)
            cover[i / 16] += mv_on_padlock((i / 16 % LOCK_PX + (i % 4 + 0.5) / 4) / LOCK_PX,
                                           (i / 16 / LOCK_PX + (i / 4 % 4 + 0.5) / 4) / LOCK_PX);
        made = true;
    }
    for (size_t i = 0; i < (size_t)MV_W * MV_H * 2; i += 2) { /* 15/64 of the picture, the rest grey */
        d[i] = (uint8_t)((cv[i] * 15 + 128 * 49) >> 6);
        d[i + 1] = (uint8_t)((cv[i + 1] * 15 + 33 * 49) >> 6);
    }
    const int x = (MV_W - LOCK_PX) / 2, y = (MV_H - LOCK_PX) / 2;
    for (int i = 0; i < LOCK_PX * LOCK_PX; i++) {
        uint8_t *p = d + (size_t)(y + i / LOCK_PX) * MV_W * 2 + (size_t)(x + i % LOCK_PX) * 2;
        int c = i & 1 ? 162 : 58; /* V, U */
        p[0] = (uint8_t)(p[0] + (c - p[0]) * cover[i] / 16);
        p[1] = (uint8_t)(p[1] + (170 - p[1]) * cover[i] / 16);
    }
}

/* View i onto the canvas if its picture or labels changed. True: drawn. */
static bool mv_draw_view(struct mv *s, int i, const bool *vis, uint64_t now)
{
    struct mv_view *v = &s->vw[i];
    int k = v->k;
    struct mv_rx *r = k ? &s->rx[k - 1] : NULL;
    bool live = r && r->recv && r->got && now - r->frame <= 3000;
    char unreach[96] = "";
    if (r && r->recv && !r->got && r->unreach[0])
        snprintf(unreach, sizeof unreach, "unreachable at %s", r->unreach);
    const char *note = !k ? "" : !mix.src[k - 1].set ? "" : live ? "" :
                       r->recv && r->got ? "no video" : unreach[0] ? unreach : r->recv ? "connecting" :
                       vis[k - 1] ? "on the network" : "not found";
    if (i >= 2 && !live && v->has && k && mix.src[k - 1].set) { /* its last picture would look live: grey */
        uyvy_fill(v->px, v->w * 2, 0, 0, v->w, v->h, MV_Y_EMPTY, 128, 128);
        v->has = false;
        v->dirty = true;
    }
    char label[200], num[16] = "";
    int tally = i == 0 ? MIX_PREVIEW : i == 1 ? MIX_PROGRAM :
                (k == s->prog && !s->blank) || (k && s->on_ovl[k - 1]) ? MIX_PROGRAM : k == s->prev ? MIX_PREVIEW : 0;
    const uint8_t *border = tally == MIX_PROGRAM ? mv_red : tally == MIX_PREVIEW ? mv_green : mv_grey;
    if (k)
        snprintf(num, sizeof num, "%d", k);
    const char *name = k && mix.src[k - 1].set ? mix_label(k) : "";
    if (i < 2)
        snprintf(label, sizeof label, "%s   %s  %s%s", i ? "PROGRAM" :
                 s->locked ? "PREVIEW  (CONTROLS LOCKED)" : "PREVIEW", num, name,
                 i && s->blank ? "   BLANK" : i && s->frozen ? (s->ovl ? "   FROZEN  +  OVERLAY" : "   FROZEN")
                                                             : s->ovl ? "   +  OVERLAY" : "");
    else
        snprintf(label, sizeof label, "%s  %s%s", num, name, k && s->on_ovl[k - 1] ? "   (overlay)" : "");
    char sig[sizeof v->sig];
    snprintf(sig, sizeof sig, "%s|%s|%d", label, note, tally);
    if (!v->dirty && !strcmp(sig, v->sig))
        return false;
    snprintf(v->sig, sizeof v->sig, "%s", sig);
    v->dirty = false;
    mv_compose(s->cv, v, s->face, i < 2, label, i == 1 && s->blank ? "BLANK" : note, border);
    return true;
}

/* Onto the canvas: the views whose picture or labels changed; out when one did, or once a second. */
void mv_draw(struct mv *s, uint64_t now)
{
    bool changed = false;
    pthread_mutex_lock(&mix.lock);
    bool vis[MIX_SRC];
    memcpy(vis, mix.visible, sizeof vis);
    pthread_mutex_unlock(&mix.lock);
    s->locked = mix_locked();
    for (int i = 0; i < MV_VIEWS; i++)
        changed |= mv_draw_view(s, i, vis, now);
    if (!changed && now - s->last_post < 1000)
        return;
    uint8_t *out = s->cv;
    if (s->locked && (s->lk || (s->lk = malloc((size_t)MV_W * MV_H * 2)))) {
        mv_lock_screen(s->cv, s->lk);
        out = s->lk;
    }
    NDIlib_video_frame_v2_t f = { .xres = MV_W, .yres = MV_H, .FourCC = NDIlib_FourCC_video_type_UYVY,
                                  .frame_rate_N = MV_FPS, .frame_rate_D = 1, .picture_aspect_ratio = 16.0f / 9.0f,
                                  .frame_format_type = NDIlib_frame_format_type_progressive, .timecode = 0,
                                  .p_data = out, .line_stride_in_bytes = MV_W * 2, .timestamp = INT64_MAX };
    uint64_t us = clock_us(CLOCK_MONOTONIC);
    for (int i = 0; i < s->nm; i++)
        post_frame(s->M[i], &f, us);
    if (ndi_out_wants(s->NM, now))
        ndi_out_put(s->NM, out, MV_FPS, 1, now);
    s->last_post = now;
}
