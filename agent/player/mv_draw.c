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
                 mix_locked() ? "PREVIEW  (CONTROLS LOCKED)" : "PREVIEW", num, name,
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
    for (int i = 0; i < MV_VIEWS; i++)
        changed |= mv_draw_view(s, i, vis, now);
    if (!changed && now - s->last_post < 1000)
        return;
    NDIlib_video_frame_v2_t f = { .xres = MV_W, .yres = MV_H, .FourCC = NDIlib_FourCC_video_type_UYVY,
                                  .frame_rate_N = MV_FPS, .frame_rate_D = 1, .picture_aspect_ratio = 16.0f / 9.0f,
                                  .frame_format_type = NDIlib_frame_format_type_progressive, .timecode = 0,
                                  .p_data = s->cv, .line_stride_in_bytes = MV_W * 2, .timestamp = INT64_MAX };
    uint64_t us = clock_us(CLOCK_MONOTONIC);
    for (int i = 0; i < s->nm; i++)
        post_frame(s->M[i], &f, us);
    if (ndi_out_wants(s->NM, now))
        ndi_out_put(s->NM, s->cv, MV_FPS, 1, now);
    s->last_post = now;
}
