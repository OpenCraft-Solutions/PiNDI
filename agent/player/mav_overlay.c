/* The overlay for PROGRAM's NDI output: its newest picture; PROGRAM again when it changes, or when the
 * overlay goes on or off. */
#include "mav.h"
#include "mix_compose.h"
#include "mix_state.h"
#include "overlay_blend.h"
#include "pacing.h"

/* The program display's newest picture, when it has a new one (never waited for). True: a new one. */
static bool mav_overlay_take(struct mav *s)
{
    bool fresh = false;
    unsigned seq = __atomic_load_n(&mix.ovl_seq, __ATOMIC_ACQUIRE);
    if (seq != s->o_seq && !pthread_mutex_trylock(&mix.ovl_lock)) {
        s->o_seq = mix.ovl_seq;
        if (mix.ovl_has) { /* taken by swapping buffers, not copied (6 MB): mv_ovl_take fills them anew */
            uint8_t *t = s->oy;
            s->oy = mix.ovl_y;
            mix.ovl_y = t;
            t = s->oa;
            s->oa = mix.ovl_a;
            mix.ovl_a = t;
        }
        s->ohas = fresh = mix.ovl_has;
        pthread_mutex_unlock(&mix.ovl_lock);
    }
    return fresh;
}

/* Our own overlay receiver's pictures. True: a new one converted. */
static bool mav_overlay_receive(struct mav *s, uint64_t now)
{
    struct mix_rx *orx = &s->orx;
    bool fresh = false;
    NDIlib_video_frame_v2_t v;
    for (int n = 0; n < 4; n++) {
        NDIlib_frame_type_e t = ndi->recv_capture_v3(orx->recv, &v, NULL, NULL, 0);
        if (t == NDIlib_frame_type_video) {
            if (!orx->got)
                LOG("mixer: NDI output PROGRAM: overlay %s, first picture (%dx%d)", orx->src, v.xres, v.yres);
            orx->got = true;
            orx->frame = now;
            /* Converted only while shown, at most 30 times a second. */
            if (s->ovl_on && s->orx_need && (!s->ohas || now - s->o_conv >= (uint64_t)mix_ovl_ms())) {
                if (mv_ovl_take(&v, s->oy, s->oa, 1920, 1080)) {
                    s->ohas = fresh = true;
                    s->o_conv = now;
                } else if (!s->o_noalpha_logged) {
                    LOG("mixer: NDI output PROGRAM: the overlay %s has no alpha channel: not shown", orx->src);
                    s->o_noalpha_logged = true;
                }
            }
            ndi->recv_free_video_v2(orx->recv, &v);
        } else if (t == NDIlib_frame_type_error) {
            orx->alive = 0;
            break;
        } else if (t == NDIlib_frame_type_none) {
            break;
        }
    }
    int t = s->ovl_on ? MIX_PROGRAM : 0;
    if (orx->tally != t) {
        NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM };
        ndi->recv_set_tally(orx->recv, &tl);
        orx->tally = t;
    }
    if (ndi->recv_get_no_connections(orx->recv) > 0)
        orx->alive = now;
    if (now > orx->alive && now - orx->alive > 3000) {
        LOG("mixer: NDI output PROGRAM: overlay %s lost", orx->src);
        ndi->recv_destroy(orx->recv);
        orx->recv = NULL;
        s->ohas = false;
    }
    return fresh;
}

/* A source sending video: its next picture comes with the newest overlay anyway (mav_video), so a new overlay
 * picture doesn't send its last one again; that would add pictures between its own, unevenly. */
#define OVL_STILL_MS 66

/* PROGRAM (frozen or not) and PREVIEW again, with the overlay or without: when it goes on or off, and for a new
 * overlay picture over a picture that stands still (frozen, or a source that sends on change only). */
static void mav_overlay_show(struct mav *s, uint64_t now, bool fresh)
{
    struct mix_rx *p = &s->rx[s->ip], *vr = s->vr;
    if (!s->ovl_on)
        s->ohas = false; /* stale once it goes on again: wait for a new picture */
    bool shown = s->ovl_on && s->ohas, toggled = shown != s->ndi_ovl;
    const uint8_t *y = shown ? s->oy : NULL, *a = shown ? s->oa : NULL;
    int np = mix.composed ? s->np : 0, nv = mix.composed && !s->prev_splash ? s->nv : 0; /* else on their planes */
    uint64_t us = clock_us(CLOCK_MONOTONIC);
    if ((fresh || toggled) && !s->blank && !s->fading && s->frozen && s->fz_ok)
        mix_ndi_video(s->NP, s->P, np, NULL, s->fz, y, a, us, toggled, now);
    else if (!s->blank && !s->fading && !s->frozen && p->held && s->prog_shown &&
             (toggled || (fresh && now - p->frame > OVL_STILL_MS)))
        mix_ndi_video(s->NP, s->P, np, &p->last, NULL, y, a, us, toggled, now);
    if (vr->held && (toggled || (fresh && now - vr->frame > OVL_STILL_MS)))
        mix_ndi_video(s->NV, s->V, nv, &vr->last, NULL, y, a, us, toggled, now); /* PREVIEW has it too */
    s->ndi_ovl = shown;
}

void mav_overlay(struct mav *s, uint64_t now)
{
    if (s->orx.recv && (!s->orx_need || s->shared)) {
        LOG("mixer: NDI output PROGRAM: %s, disconnecting the overlay %s",
            s->shared ? "the overlay from the program display" : "no one receives it", s->orx.src);
        ndi->recv_destroy(s->orx.recv);
        s->orx.recv = NULL;
        s->ohas = s->ndi_ovl = false;
    }
    bool fresh = false;
    if (s->shared && s->orx_need)
        fresh = mav_overlay_take(s);
    else if (s->shared)
        s->ohas = s->ndi_ovl = false;
    if (s->orx.recv)
        fresh |= mav_overlay_receive(s, now);
    if (s->orx.recv || (s->shared && s->orx_need))
        mav_overlay_show(s, now, fresh);
}
