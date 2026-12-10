/* What the program outputs show: cuts, blank, freeze, and the splash or the last picture held. */
#include "mav.h"
#include "audio_out.h"
#include "frame.h"
#include "mix_compose.h"
#include "mix_state.h"
#include "pacing.h"

static void mav_post_black(struct mav *s)
{
    if (s->black.p_data)
        for (int i = 0; i < s->np; i++)
            post_frame(s->P[i], &s->black, clock_us(CLOCK_MONOTONIC));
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
        mix_post(s->P, s->np, &rx[ip].last, s->ubuf, s->uniform, clock_us(CLOCK_MONOTONIC));
        mix_ndi_video(s->NP, &rx[ip].last, NULL, s->noy, s->noa, true, now);
        s->prog_splash = false;
        s->prog_shown = true;
    } else if (!s->fading && !s->blank && s->prog_shown) { /* to a source with no picture yet: black until one */
        mav_post_black(s);
        mix_ndi_video(s->NP, NULL, NULL, NULL, NULL, true, now);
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
    if (s->blank)
        mav_post_black(s);
    else if (p->held)
        mix_post(s->P, s->np, &p->last, s->ubuf, s->uniform, clock_us(CLOCK_MONOTONIC));
    if (s->blank)
        mix_ndi_video(s->NP, NULL, NULL, NULL, NULL, true, now); /* black */
    else if (p->held)
        mix_ndi_video(s->NP, &p->last, NULL, s->noy, s->noa, true, now);
    s->prog_shown = true;
    s->prog_since = now;
    s->prog_splash = false;
}

/* Freeze: the program outputs keep their picture (nothing new is posted); back: the newest at once. */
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
    if (s->frozen && s->fz_ok) {
        mix_ndi_video(s->NP, NULL, s->fz, s->noy, s->noa, true, now);
    } else if (!s->blank && p->held) {
        mix_post(s->P, s->np, &p->last, s->ubuf, s->uniform, clock_us(CLOCK_MONOTONIC));
        mix_ndi_video(s->NP, &p->last, NULL, s->noy, s->noa, true, now);
    }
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
