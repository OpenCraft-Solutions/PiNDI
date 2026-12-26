/* Taking what the NDI connection delivers: a picture, audio, or a PiNDI sender's offer. */
#include "rx.h"
#include "audio_play.h"
#include "codec_probe.h"
#include "frame.h"
#include "hwdec_stream.h"
#include "output.h"
#include "pacing.h"
#include "share.h"
#include "status.h"

static void capture_video(struct output *o, struct rx *r, NDIlib_video_frame_v2_t *v, uint64_t recv_us, uint64_t now,
                          bool *hx_leave)
{
    if (!r->got_frame) {
        LOG("ndi: output %d: first frame after %llu ms (%dx%d)", o->n, (unsigned long long)(now - r->recv_start),
            v->xres, v->yres);
        if (hx_decode && !r->hx_mode)
            codec_probe_start(o, r->bandwidth, r->cur_src, r->cur_url, 0);
    }
    bool shown = true;
    if (!r->hx_mode) {
        shown = post_frame(o, v, recv_us);
    } else if (!codec_is_h264((uint32_t)v->FourCC)) {
        LOG("video: output %d: %s no longer sends H.264", o->n, r->cur_src);
        *hx_leave = true;
    } else if (!hwdec_feed(o, &r->hw, v, recv_us)) {
        snprintf(r->hw_failed, sizeof r->hw_failed, "%s", r->cur_src);
        *hx_leave = true;
    }
    r->last_w = v->xres;
    r->last_h = v->yres;
    char vid[64];
    snprintf(vid, sizeof vid, "%dx%d %.2f fps", v->xres, v->yres,
             v->frame_rate_D ? (double)v->frame_rate_N / v->frame_rate_D : 0.0);
    status_set(o, !shown ? "cannot display (too big)" : r->on_backup ? "playing (backup)" : "playing", r->cur_src,
               r->cur_url, vid);
    if (strcmp(vid, o->share_video)) {
        pthread_mutex_lock(&share_mu);
        snprintf(o->share_video, sizeof o->share_video, "%s", vid);
        pthread_mutex_unlock(&share_mu);
    }
    r->splash_at = 0;
    ndi->recv_free_video_v2(r->recv, v);
    r->got_frame = true;
    r->last_frame = r->last_alive = now;
    r->failed_src[0] = 0;
}

/* What a PiNDI sender says with each connection: that it takes the remote's buttons, and its offer: (re)try it at
 * once. */
static void capture_metadata(struct output *o, struct rx *r, NDIlib_metadata_frame_t *md, uint64_t now)
{
    char url[96];
    if (forward_offered(md->p_data))
        forward_ndi(o, r->recv);
    if (r->offer_ok && offer_parse(md->p_data, r->cur_url, url, sizeof url)) {
        if (strcmp(url, r->offer_url) || strcmp(r->cur_src, r->offer_src)) { /* a new offer: tried at once */
            LOG("ndi: output %d: %s offers H.264 over SRT (%s)", o->n, r->cur_src, url);
            r->offer_warned = false;
            r->offer_fails = 0;
            r->offer_retry_at = now;
        } /* the same one again (NDI reconnected): when its wait after a failure is over */
        snprintf(r->offer_url, sizeof r->offer_url, "%s", url);
        snprintf(r->offer_src, sizeof r->offer_src, "%s", r->cur_src);
    }
    ndi->recv_free_metadata(r->recv, md);
}

/* *now: when it came. *hx_leave: the hardware decoder can't go on with this stream. */
NDIlib_frame_type_e rx_capture(struct output *o, struct rx *r, uint64_t *now, bool *hx_leave)
{
    NDIlib_video_frame_v2_t v;
    NDIlib_audio_frame_v3_t a;
    /* HX: never wait on the decoder (NDI drops frames it can't hand over, which breaks the H.264
     * references); while pictures are in flight, come back every few ms to collect them. */
    int wait = !r->hx_mode ? 100 : r->hw.fed > r->hw.decoded ? 4 : 20;
    NDIlib_metadata_frame_t md;
    NDIlib_frame_type_e t = ndi->recv_capture_v3(r->recv, &v, r->audio_on ? &a : NULL, &md, wait);
    uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
    *now = now_ms();
    *hx_leave = false;
    if (t == NDIlib_frame_type_video)
        capture_video(o, r, &v, recv_us, *now, hx_leave);
    if (t == NDIlib_frame_type_audio) {
        audio_play(o, &a);
        share_audio(o, &a);
        ndi->recv_free_audio_v3(r->recv, &a);
    }
    if (t == NDIlib_frame_type_metadata)
        capture_metadata(o, r, &md, *now);
    return t;
}
