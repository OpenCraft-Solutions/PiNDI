/* Watching the connection: audio stopping, reconnects, the codec check, statistics, and losing the stream. */
#include "rx.h"
#include "audio_out.h"
#include "codec_probe.h"
#include "frame.h"
#include "output.h"
#include "status.h"

/* Returns the connections to the sender. */
int rx_health(struct output *o, struct rx *r, uint64_t now)
{
    /* As in the local feed: last_frame can be a millisecond after now, so not now - last_frame. */
    if (r->audio_on && r->got_frame && o->au.last_frame + 3000 < now && now - r->recv_start > 3000) {
        audio_close(o); /* stream without audio, or it stopped */
        audio_info(o, "no audio in this stream");
    }
    int conns = ndi->recv_get_no_connections(r->recv);
    if (conns > 0 && now > r->last_alive)
        r->last_alive = now;
    /* The sender came back (e.g. restarted with another codec): the NDI library reconnects by itself,
     * so check the codec again, or HX would stay decoded in software. A reconnect within a minute of
     * the last check (a flaky link drops often) is checked when that minute is up, not forgotten. */
    if (conns > 0 && r->prev_conns == 0 && r->got_frame && !r->hx_mode && hx_decode)
        r->recheck = true;
    /* A reconnect too quick to see (conns never 0) is caught by its symptom: frames dropped while the
     * NDI library decodes, which is what H.264 decoded in software does on a Pi 3/4. */
    if (!r->hx_mode && hx_decode && *hw_dev && r->got_frame && now - r->drop_check >= 2000) {
        NDIlib_recv_performance_t total, dropped;
        ndi->recv_get_performance(r->recv, &total, &dropped);
        if (r->drop_check && dropped.video_frames > r->drops_seen)
            r->recheck = true;
        r->drops_seen = dropped.video_frames;
        r->drop_check = now;
    }
    if (r->recheck &&
        (r->hx_mode || (conns > 0 && codec_probe_start(o, r->bandwidth, r->cur_src, r->cur_url, 60000))))
        r->recheck = false;
    /* A check that saw no picture is tried again (every 20 s at most): else an HX stream stays on the
     * NDI library's software decoding for good, a few fps on a Pi 3. */
    if (hx_decode && !r->hx_mode && r->got_frame) {
        pthread_mutex_lock(&o->lock);
        bool unknown = !o->probing && strcmp(o->probe_src, r->cur_src);
        pthread_mutex_unlock(&o->lock);
        if (unknown)
            codec_probe_start(o, r->bandwidth, r->cur_src, r->cur_url, 20000);
    }
    r->prev_conns = conns;
    return conns;
}

void rx_stats(struct output *o, struct rx *r, uint64_t now, int conns)
{
    if (r->stats_ms <= 0 || now - r->last_stats < (uint64_t)r->stats_ms)
        return;
    NDIlib_recv_performance_t total, dropped;
    ndi->recv_get_performance(r->recv, &total, &dropped);
    LOG("ndi: output %d stats %s: connections %d, video frames %lld received, %lld dropped", o->n, r->cur_src, conns,
        (long long)total.video_frames, (long long)dropped.video_frames);
    if (r->hx_mode)
        LOG("video: output %d: hardware decoder: %llu frames in, %llu decoded%s", o->n, (unsigned long long)r->hw.fed,
            (unsigned long long)r->hw.decoded, r->hw.need_key ? ", waiting for a keyframe" : "");
    if (o->au.frames)
        LOG("audio: output %d: %llu frames, %llu samples in (%.0f/s), %llu not played, %llu underruns, "
            "longest gap %llu ms", o->n, (unsigned long long)o->au.frames, (unsigned long long)o->au.in,
            o->au.in * 1000.0 / (now - r->last_stats + 1), (unsigned long long)o->au.dropped,
            (unsigned long long)o->au.xruns, (unsigned long long)o->au.max_gap);
    o->au.frames = o->au.in = o->au.dropped = o->au.xruns = o->au.max_gap = 0;
    r->last_stats = now;
}

/* No frames for a while: the splash; no connection or an error: the stream is lost, search again. */
void rx_lost(struct output *o, struct rx *r, uint64_t now, NDIlib_frame_type_e t)
{
    if (r->got_frame && r->frame_timeout > 0 && now - r->last_frame > (uint64_t)r->frame_timeout &&
        strcmp(o->st.state, "connected, no frames")) {
        LOG("ndi: output %d: no frames for %d ms, showing splash", o->n, r->frame_timeout);
        request_splash(o);
        status_set(o, "connected, no frames", r->cur_src, r->cur_url, "");
    }
    if (t != NDIlib_frame_type_error && !(now > r->last_alive && now - r->last_alive > 3000))
        return;
    LOG("ndi: output %d: lost %s", o->n, r->cur_src);
    if (!r->got_frame)
        snprintf(r->failed_src, sizeof r->failed_src, "%s", r->cur_src);
    ndi->recv_destroy(r->recv);
    r->recv = NULL;
    if (*o->backup && r->got_frame) {
        r->splash_at = now + 6000; /* hold the picture while the other stream takes over */
        if (!r->on_backup)
            r->search_since = now - 3000; /* the main stream just went: no grace period */
    } else {
        request_splash(o);
    }
    r->on_backup = false;
    rx_audio_reset(o, r);
}
