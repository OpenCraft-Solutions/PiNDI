/* What the program outputs show: cuts, blank, freeze, and the splash or the last picture held. */
#include "mav.h"
#include "audio_out.h"
#include "frame.h"
#include "mix_compose.h"
#include "mix_state.h"
#include "pacing.h"

/* Picture v on the program outputs (prog) or the preview outputs: their screens, their NDI output and the
 * multiview's large view of it, always together, so that none shows what the others don't. The only way a source's
 * picture gets there. Composed, they are one picture; else the screens get v as it is (the program's lay the overlay
 * over it themselves). NULL, or the program while blank: black. force: see mix_ndi_video. */
void mav_show(struct mav *s, bool prog, const NDIlib_video_frame_v2_t *v, uint64_t us, bool force, uint64_t now)
{
    struct output **os = prog ? s->P : s->V;
    int n = prog ? s->np : s->nv;
    if (prog && s->blank)
        v = NULL;
    if (mix.composed)
        ;
    else if (v)
        mix_post(os, n, v, s->ubuf, s->uniform, us);
    else if (s->black.p_data)
        for (int i = 0; i < n; i++)
            post_frame(os[i], &s->black, us);
    mix_ndi_video(prog ? s->NP : s->NV, os, mix.composed ? n : 0, v, NULL, v ? s->noy : NULL, v ? s->noa : NULL, us,
                  force, now);
}


/* A cut (or a new program): the sound starts afresh on the new source; the last picture stays up until
 * the new program's first frame, at most 3 s. A receiver that already delivers is shown at once. */
static void mav_cut(struct mav *s, uint64_t now)
{
    struct mix_rx *rx = s->rx;
    int ip = s->ip;
    if (ip == s->shown_slot && s->want_p == s->shown_k)
        return;
    for (int i = 0; i < s->np; i++) {
        audio_close(s->P[i]);
        if (strcasecmp(s->P[i]->audio_s, "off"))
            audio_info(s->P[i], "");
        s->P[i]->au.extra_ms = 0;
    }
    /* A crossfade: from the old program's receiver (kept, it is now the preview's) to the new one, both
     * with a recent picture. Otherwise, or while blank, a cut. */
    int from = s->shown_slot;
    s->fading = s->fade_req && s->can_fade && !s->blank && from >= 0 && from != ip && rx[from].k == s->shown_k &&
                rx[from].held && now - rx[from].frame <= 3000 && rx[ip].held && now - rx[ip].frame <= 3000;
    if (s->fading) {
        s->fade_from = from;
        s->fade_k = s->shown_k;
        s->fade_t0 = now;
        s->fade_post = 0;
    }
    s->shown_slot = ip;
    s->shown_k = s->want_p;
    s->prog_since = now;
    s->prog_hold = false;
    if (!s->fading && !s->blank && rx[ip].held) { /* a cut: on air at once (its last picture, if it stopped) */
        mav_show(s, true, &rx[ip].last, clock_us(CLOCK_MONOTONIC), true, now);
        s->prog_splash = false;
        s->prog_shown = true;
    } else if (!s->fading && !s->blank && s->prog_shown) { /* to a source with no picture yet: black until one */
        mav_show(s, true, NULL, clock_us(CLOCK_MONOTONIC), true, now);
    }
}

/* Blank: black once, the sound off; back: the program's newest picture at once. */
static void mav_blank(struct mav *s, uint64_t now)
{
    struct mix_rx *p = &s->rx[s->ip];
    if (s->blank == s->shown_blank)
        return;
    s->shown_blank = s->blank;
    s->fading = false;
    for (int i = 0; i < s->np; i++)
        audio_close(s->P[i]);
    if (s->blank || p->held)
        mav_show(s, true, s->blank ? NULL : &p->last, clock_us(CLOCK_MONOTONIC), true, now);
    s->prog_shown = true;
    s->prog_since = now;
    s->prog_splash = false;
    if (!s->blank)
        s->shown_frozen = false; /* frozen while blank: the picture just shown is the one held (mav_freeze) */
}

/* Freeze: the program outputs keep the newest picture (nothing new is posted); back: live at once. While blank they
 * stay black, and freeze holds the picture shown when blank ends. */
static void mav_freeze(struct mav *s, uint64_t now)
{
    struct mix_rx *p = &s->rx[s->ip];
    if (s->frozen == s->shown_frozen)
        return;
    s->shown_frozen = s->frozen;
    s->fz_ok = false;
    if (s->frozen && s->fz && s->fzc && p->held) {
        const uint8_t *u = mix_uyvy(&p->last, s->fzc);
        if (u) {
            memcpy(s->fz, u, MAV_FSZ);
            s->fz_ok = true;
        }
    }
    if (s->blank)
        return;
    if (p->held)
        mav_show(s, true, &p->last, clock_us(CLOCK_MONOTONIC), true, now);
    s->prog_since = now;
}

void mav_program(struct mav *s, uint64_t now)
{
    mav_cut(s, now);
    mav_blank(s, now);
    mav_freeze(s, now);
    struct mix_rx *p = &s->rx[s->ip];
    bool stale = (!p->got || now - p->frame > 3000) && now - s->prog_since > 3000;
    if (!s->blank && !s->frozen && !s->prog_splash && !s->prog_shown && stale) { /* nothing on air yet: the splash */
        for (int i = 0; i < s->np; i++)
            request_splash(s->P[i]);
        s->prog_splash = true;
    }
    if (s->prog_shown && !s->blank && !s->frozen && stale != s->prog_hold) {
        s->prog_hold = stale;
        if (s->prog_hold)
            LOG("mixer: program %d (%s): no video%s", s->shown_k, mix_label(s->shown_k),
                p->got ? ", its last picture held" : "");
        else
            LOG("mixer: program %d (%s): video again", s->shown_k, mix_label(s->shown_k));
    }
}
