/* New pictures from the multiview's receivers: the newest of each source kept for drawing; tally to the
 * senders; lost sources. */
#include "mv_state.h"
#include "mix_rx.h"
#include "mix_sources.h"

/* Sources on air as the overlay (the same stream also set up as a source): program tally while they are. */
static void mv_on_overlay(struct mv *s)
{
    memset(s->on_ovl, 0, sizeof s->on_ovl);
    for (int k = 0; k < MIX_SRC && s->ovl && *mix.ovl; k++)
        s->on_ovl[k] = mix.src[k].set && !strcasecmp(mix.src[k].stream, mix.ovl) &&
                       (!*mix.ovl_ip || !*mix.src[k].ip || !strcmp(mix.src[k].ip, mix.ovl_ip));
}

static void mv_tally(struct mv *s, int k)
{
    struct mv_rx *r = &s->rx[k];
    int t = (k + 1 == s->prog && !s->blank) || s->on_ovl[k] ? MIX_PROGRAM : k + 1 == s->prev ? MIX_PREVIEW : 0;
    if (r->tally != t) {
        NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM, .on_preview = t == MIX_PREVIEW };
        ndi->recv_set_tally(r->recv, &tl);
        r->tally = t;
    }
}

/* Up to 4 pictures, the newest kept. */
static void mv_capture(struct mv_rx *r, int k, uint64_t now)
{
    for (int n = 0; n < 4; n++) {
        NDIlib_video_frame_v2_t v;
        NDIlib_frame_type_e ft = ndi->recv_capture_v3(r->recv, &v, NULL, NULL, 0);
        if (ft == NDIlib_frame_type_error) {
            r->alive = 0;
            break;
        }
        if (ft != NDIlib_frame_type_video) {
            if (ft == NDIlib_frame_type_none)
                break;
            continue;
        }
        if (mix_fields(&v, k + 1)) {
            ndi->recv_free_video_v2(r->recv, &v);
            mv_rx_close(r);
            break;
        }
        if (!r->got)
            LOG("mixer: multiview: source %d: first frame after %llu ms (%dx%d)", k + 1,
                (unsigned long long)(now - r->start), v.xres, v.yres);
        if (r->held)
            ndi->recv_free_video_v2(r->recv, &r->last);
        r->last = v;
        r->held = r->new_tile = true;
        r->got = true;
        r->frame = r->alive = now;
    }
}

/* No video for 3 s: said so; no connection for 3 s: lost, made again once discovery lists it. */
static void mv_watch(struct mv_rx *r, int k, uint64_t now)
{
    int conns = ndi->recv_get_no_connections(r->recv);
    if (conns > 0 && now > r->alive)
        r->alive = now;
    if (r->got && now - r->frame > 3000 && r->lvl != MS_NOVIDEO) {
        r->lvl = MS_NOVIDEO;
        mix_source_state(false, k + 1, MS_NOVIDEO, NULL);
    }
    if (now > r->alive && now - r->alive > 3000) {
        LOG("mixer: multiview: source %d: lost %s", k + 1, r->src);
        mv_rx_close(r);
        r->lvl = MS_NOTFOUND;
        mix_source_state(false, k + 1, MS_NOTFOUND, NULL);
    }
}

void mv_receive(struct mv *s, uint64_t now)
{
    mv_on_overlay(s);
    for (int k = 0; k < MIX_SRC; k++) {
        struct mv_rx *r = &s->rx[k];
        if (!r->recv)
            continue;
        mv_tally(s, k);
        mv_capture(r, k, now);
        if (r->recv) /* still open: an interlaced source's is closed, to be made again for whole frames */
            mv_watch(r, k, now);
    }
}
