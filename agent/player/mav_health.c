/* Watching the receivers: lost sources, audio stopping, the outputs' status, the Pi behind, statistics. */
#include "mav.h"
#include "audio_out.h"
#include "mix_sources.h"
#include "mix_state.h"

/* Lost sources: no connection for 3 s. The receiver is made again once discovery lists it. */
void mav_lost(struct mav *s, uint64_t now)
{
    for (int i = 0; i < 2; i++) {
        struct mix_rx *r = &s->rx[i];
        if (!r->recv)
            continue;
        int conns = ndi->recv_get_no_connections(r->recv);
        if (conns > 0 && now > r->alive)
            r->alive = now;
        if (r->got && now - r->frame > 3000)
            mix_source_state(true, r->k, MS_NOVIDEO, NULL);
        if (now > r->alive && now - r->alive > 3000) {
            LOG("mixer: source %d (%s): lost %s", r->k, mix_label(r->k), r->src);
            mix_rx_close(r);
            mix_source_state(true, r->k, MS_NOTFOUND, NULL);
        }
    }
}

void mav_status(struct mav *s, uint64_t now)
{
    struct mix_rx *p = &s->rx[s->ip];
    if (s->np) {
        for (int i = 0; i < s->np; i++)
            if (!s->blank && strcasecmp(s->P[i]->audio_s, "off") && p->got && s->P[i]->au.last_frame + 3000 < now &&
                now - s->prog_since > 3000 && s->P[i]->au.pcm) {
                audio_close(s->P[i]);
                audio_info(s->P[i], "no audio in this stream");
            }
        mix_status(s->P, s->np, p, now);
    }
    if (s->nv)
        mix_status(s->V, s->nv, s->vr, now);
}

/* Behind: the program's receiver dropping frames (the CPU can't keep up), or memory short. The preview,
 * the multiview's small views and the overlay for NDI PROGRAM then come fewer a second, until 30 s
 * without either. */
void mav_behind(struct mav *s, uint64_t now)
{
    if (now - s->behind_check < 2000)
        return;
    s->behind_check = now;
    NDIlib_recv_instance_t recv = s->rx[s->ip].recv;
    long long tot = 0, drop = 0;
    if (recv) {
        NDIlib_recv_performance_t total, dropped;
        ndi->recv_get_performance(recv, &total, &dropped);
        tot = total.video_frames;
        drop = dropped.video_frames;
    }
    bool same = recv && recv == s->behind_recv; /* its counters, since the last check */
    long long dt = same ? tot - s->behind_tot : 0, dd = same ? drop - s->behind_drop : 0;
    s->behind_recv = recv;
    s->behind_tot = tot;
    s->behind_drop = drop;
    long avail = mem_available_mb();
    bool now_behind = (dd > 2 && dd * 20 > dt) || (avail >= 0 && avail < 100);
    if (now_behind)
        s->behind_at = now;
    bool behind = mix_is_behind() ? now - s->behind_at < 30000 : now_behind;
    if (behind == mix_is_behind())
        return;
    __atomic_store_n(&mix.behind, behind, __ATOMIC_RELAXED);
    mix.ndi[1].max_fps = mix_preview_fps();
    if (behind)
        LOG("mixer: the Pi is behind (%lld of %lld program frames dropped, %ld MB available): the "
            "preview and the multiview slowed down", dd, dt, avail);
    else
        LOG("mixer: caught up: the preview and the multiview at full rate again");
    mix_publish();
}

void mav_stats(struct mav *s, uint64_t now)
{
    if (s->stats_ms <= 0 || now - s->last_stats < (uint64_t)s->stats_ms)
        return;
    for (int i = 0; i < 2; i++) {
        if (!s->rx[i].recv)
            continue;
        NDIlib_recv_performance_t total, dropped;
        ndi->recv_get_performance(s->rx[i].recv, &total, &dropped);
        LOG("mixer: %s %s: video frames %lld received, %lld dropped", i == s->ip ? "program" : "preview",
            s->rx[i].src, (long long)total.video_frames, (long long)dropped.video_frames);
    }
    s->last_stats = now;
}
