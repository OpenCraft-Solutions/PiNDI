/* The multiview's thread. Its steps are in mv_setup.c, mv_receive.c, mv_frames.c and mv_draw.c, its state in
 * mv_state.h. */
#include "multiview.h"
#include "mv_state.h"
#include "pacing.h"

#include <math.h>

/* The next tick on a grid of refreshes (one at vbl + phase, every per), period after the last (0: none yet), all
 * in monotonic us. From now when there is none or it is far behind; half a refresh of leeway then, so the refresh
 * aimed for stays the one aimed for until it comes. */
static uint64_t vbl_next(double vbl, double phase, double per, double period, uint64_t last, uint64_t now_us)
{
    double base = vbl + phase, want = last ? (double)last + period - per / 2 : 0;
    if (want < (double)now_us - per / 2)
        want = (double)now_us - per / 2;
    return (uint64_t)(base + ceil((want - base) / per) * per);
}

/* When the next picture is due on the multiview's screen, monotonic us; 0: by the clock (rate_due) instead (no
 * screen, or one whose refresh rate isn't a multiple of MV_FPS, as 50 Hz). Pictures come every n refreshes, at
 * the point within a refresh that puts them on the screen (commit_buf) about a third into one: early enough
 * that even a slow one makes the next refresh, so each stays exactly n refreshes. A clock at exactly MV_FPS
 * beside the screen's would sit where its jitter flips pictures between 1 and 3 refreshes. */
#define MV_COMMIT_AT 0.35
static uint64_t mv_tick_at(struct mv *s, uint64_t now_us)
{
    if (!s->nm)
        return 0;
    struct output *o = s->M[0];
    pthread_mutex_lock(&o->lock);
    uint64_t vbl = o->pace.vbl_us;
    double per = refresh_us(o);
    pthread_mutex_unlock(&o->lock);
    double want_p = 1e6 / MV_FPS, n = round(want_p / per), period = n * per;
    if (!vbl || n < 1 || fabs(period - want_p) > want_p * 0.02 || now_us > vbl + 1000000) /* no flips: stale */
        return 0;
    uint64_t c = __atomic_load_n(&o->commit_us, __ATOMIC_RELAXED);
    if (c && c != s->vbl_commit) { /* a picture went up: where in a refresh, and a step towards where it should */
        s->vbl_commit = c;
        double x = fmod(((double)c - (double)vbl) / per, 1), e = MV_COMMIT_AT - (x < 0 ? x + 1 : x);
        e -= round(e); /* the short way round */
        s->vbl_phase = fmod(s->vbl_phase + 0.1 * e * per + per, per);
    }
    return vbl_next((double)vbl, s->vbl_phase, per, period, s->vbl_tick, now_us);
}

void *mix_mv_thread(void *arg)
{
    (void)arg;
    struct mv st, *s = &st;
    bool ok = mv_init(s);
    while (running && ok) {
        uint64_t now = now_ms();
        mix_poll();
        pthread_mutex_lock(&mix.lock);
        s->prog = mix.program;
        s->prev = mix.preview;
        s->blank = mix.blank;
        s->ovl = mix.overlay && !mix.blank;
        s->frozen = mix.freeze;
        pthread_mutex_unlock(&mix.lock);
        if (!mv_usable(s)) {
            mv_idle(s, now);
            continue;
        }
        if (!s->was_usable) { /* a monitor came: everything onto the canvas again */
            for (int i = 0; i < MV_VIEWS; i++)
                s->vw[i].sig[0] = 0;
            s->last_post = 0;
            s->was_usable = true;
        }
        if (mv_ensure_finder(s, now) || mv_connect(s, now))
            continue;
        /* The large views: labelled with the preview and program; their pictures are NDI PREVIEW's and PROGRAM's
         * (mix_ndi_video), taken in mv_take_pictures. */
        s->vw[0].k = s->prev;
        s->vw[1].k = s->prog;
        mv_receive(s, now);
        uint64_t now_us = clock_us(CLOCK_MONOTONIC), at = mv_tick_at(s, now_us);
        if (at ? now_us < at : !rate_due(&s->next_tick, now, MV_FPS)) {
            usleep(at && at - now_us < 5000 ? (useconds_t)(at - now_us) : 5000);
            continue;
        }
        s->vbl_tick = at;
        mv_take_pictures(s, now);
        mv_draw(s, now);
    }
    mv_cleanup(s);
    return NULL;
}
