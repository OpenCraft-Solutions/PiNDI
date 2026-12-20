/* Which receiver holds the program and which the preview, what the preview outputs show, and the tally. */
#include "mav.h"
#include "mix_compose.h"
#include "mix_sources.h"
#include "mix_state.h"
#include "frame.h"
#include "pacing.h"

/* Receiver i now for source k: the one it had is let go. */
static void mav_retarget(struct mav *s, int i, int k)
{
    if (s->rx[i].k)
        mix_source_state(true, s->rx[i].k, MS_NOTFOUND, NULL);
    mix_rx_close(&s->rx[i]);
    s->rx[i].k = k;
}

/* A cut that swaps the program and the preview keeps both receivers. */
void mav_assign(struct mav *s)
{
    struct mix_rx *rx = s->rx;
    int ip = rx[0].k == s->want_p ? 0 : rx[1].k == s->want_p ? 1 : -1;
    int iv = !s->want_v ? -1 : rx[0].k == s->want_v && ip != 0 ? 0 : rx[1].k == s->want_v && ip != 1 ? 1 : -1;
    if (ip < 0)
        ip = iv == 0 ? 1 : 0;
    if (s->want_v && iv < 0)
        iv = 1 - ip;
    if (rx[ip].k != s->want_p)
        mav_retarget(s, ip, s->want_p);
    if (iv >= 0 && rx[iv].k != s->want_v)
        mav_retarget(s, iv, s->want_v);
    if (iv < 0 && rx[1 - ip].k) /* program and preview are the same source: one receiver */
        mav_retarget(s, 1 - ip, 0);
    s->ip = ip;
    s->iv = iv;
}

/* The preview outputs: the preview's receiver, or the program's when both are the same source. */
void mav_preview(struct mav *s, uint64_t now)
{
    struct mix_rx *vr = s->iv >= 0 ? &s->rx[s->iv] : &s->rx[s->ip];
    s->vr = vr;
    if (vr->k != s->shown_vk) {
        s->shown_vk = vr->k;
        s->prev_since = now;
        if (vr->held) { /* after a cut: the old program, at once (its last picture, if it stopped) */
            mav_show(s, false, &vr->last, clock_us(CLOCK_MONOTONIC), true, now);
            s->prev_splash = false;
        }
    }
    if (!s->prev_splash && (!vr->got || now - vr->frame > 3000) && now - s->prev_since > 3000) {
        for (int i = 0; i < s->nv; i++)
            request_splash(s->V[i]);
        if (!vr->held) /* black, not the last picture of the source before */
            mix_ndi_video(s->NV, NULL, 0, NULL, NULL, NULL, NULL, 0, true, now);
        s->prev_splash = true;
    }
}

/* Tally: the senders' tally lights. */
void mav_tally(struct mav *s)
{
    for (int i = 0; i < 2; i++) {
        int t = i == s->ip && !s->blank ? MIX_PROGRAM : i == s->iv ? MIX_PREVIEW : 0;
        if (s->rx[i].recv && s->rx[i].tally != t) {
            NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM, .on_preview = t == MIX_PREVIEW };
            ndi->recv_set_tally(s->rx[i].recv, &tl);
            s->rx[i].tally = t;
        }
    }
}
