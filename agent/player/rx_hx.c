/* NDI|HX: H.264 from the sender (the format check says so) goes to the hardware decoder; back to the
 * NDI library's decoding when the sender changes codec or the hardware decoder fails. */
#include "rx.h"
#include "device.h"
#include "codec_probe.h"
#include "hwdec_stream.h"
#include "output.h"

/* The codec check found H.264 from our stream, and the hardware decoder hasn't failed on it. */
static bool hx_wanted(struct output *o, struct rx *r)
{
    bool to_hx = false;
    if (!r->hx_mode && r->got_frame && *hw_dev && o->has_nv12 && !o->sw && strcmp(r->hw_failed, r->cur_src)) {
        pthread_mutex_lock(&o->lock);
        to_hx = o->probe_codec && !strcmp(o->probe_codec, "NDI|HX (H.264)") && !strcmp(o->probe_src, r->cur_src);
        o->probe_codec = to_hx ? NULL : o->probe_codec;
        pthread_mutex_unlock(&o->lock);
    }
    return to_hx;
}

/* A new receiver for the stream, with compressed frames (to_hx) or decoded ones. */
static void hx_reconnect(struct output *o, struct rx *r, uint64_t now, bool to_hx, bool hx_leave)
{
    NDIlib_recv_create_v3_t rc = {
        .source_to_connect_to = { .p_ndi_name = r->cur_src, .p_url_address = *r->cur_url ? r->cur_url : NULL },
        .color_format = to_hx ? (NDIlib_recv_color_format_e)302 /* compressed_v3: SpeedHQ, H.264 */ : r->color,
        .bandwidth = r->bandwidth,
        .allow_video_fields = false,
        .p_ndi_recv_name = r->recv_name,
    };
    if (hx_leave)
        hwdec_close(o, &r->hw);
    NDIlib_recv_instance_t r2 = NULL;
    if (to_hx && !hwdec_open(o, &r->hw, hw_dev, r->last_w, r->last_h))
        snprintf(r->hw_failed, sizeof r->hw_failed, "%s", r->cur_src);
    else
        r2 = ndi->recv_create_v3(&rc);
    if (r2) {
        ndi->recv_destroy(r->recv);
        r->recv = r2;
        r->hx_mode = to_hx;
        r->key_asked = 0;
        if (to_hx) {
            char buf[512], path[64];
            snprintf(buf, sizeof buf, "source=%s\ncodec=NDI|HX (H.264), hardware decoded\n", r->cur_src);
            snprintf(path, sizeof path, RUN_DIR "/out%d.codec", o->n);
            write_file_atomic(path, buf);
        }
        r->last_alive = now + 5000;
        if (!to_hx && hx_decode)
            codec_probe_start(o, r->bandwidth, r->cur_src, r->cur_url, 0); /* which codec now? */
    } else if (to_hx) {
        hwdec_close(o, &r->hw);
    } else { /* no receiver for the NDI library's decoding: reconnect from scratch */
        ndi->recv_destroy(r->recv);
        r->recv = NULL;
        r->hx_mode = false;
    }
}

/* True: no receiver left, start over. */
bool rx_hx(struct output *o, struct rx *r, uint64_t now, bool hx_leave)
{
    if (r->hx_mode && !hx_leave) {
        hwdec_poll(o, &r->hw, 0);
        if (r->hw.need_key && ndi_request_keyframe && now - r->key_asked > 1000) {
            ndi_request_keyframe(r->recv); /* don't wait for the sender's next one */
            r->key_asked = now;
        }
    }
    bool to_hx = hx_wanted(o, r);
    if (!to_hx && !hx_leave)
        return false;
    hx_reconnect(o, r, now, to_hx, hx_leave);
    return !r->recv;
}
