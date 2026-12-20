/* H.264 pictures received over RTP or SRT, to the decoder and the display. */
#include "h264_rx.h"
#include "device.h"
#include "h264_sps.h"
#include "hwdec.h"
#include "hwdec_stream.h"
#include "output.h"
#include "rtp_depack.h"
#include "swdec.h"

void h264_rx_close(struct output *o, struct h264_rx *r)
{
    if (r->hw_on)
        hwdec_close(o, &r->hw);
    if (r->sw_on)
        swdec_close(&r->sw);
    r->hw_on = r->sw_on = false;
    for (int *fd = &r->vfd; fd <= &r->afd; fd++) {
        if (*fd >= 0)
            close(*fd);
        *fd = -1;
    }
}

/* A complete picture in r->dp (sent: its capture time, 100 ns UTC, or INT64_MAX). The decoder is chosen at
 * the first keyframe, when the size is known: the hardware one (Pi 3/4) if this display can show its
 * pictures, else libavcodec. kind: "H.264 RTP" or "H.264 SRT"; tag: "rtp" or "srt" (logs). vid gets the
 * picture size. False if nothing here decodes it; *shown: false if the display can't show what it decoded. */
bool h264_picture(struct output *o, struct h264_rx *r, const char *kind, const char *tag, const char *src,
                         const char *from, char *vid, size_t vidn, int64_t sent, uint64_t recv_us, bool *shown)
{
    struct rtp_depack *dp = &r->dp;
    if (dp->new_sps) {
        int w, h;
        if (sps_size(dp->sps, dp->sps_len, &w, &h) && (w != r->w || h != r->h)) {
            LOG("%s: output %d: %dx%d H.264 from %s", tag, o->n, w, h, from);
            r->w = w;
            r->h = h;
            snprintf(vid, vidn, "%dx%d", w, h); /* the frame rate follows */
        }
        dp->new_sps = false;
    }
    if (!r->chosen && dp->key && r->w) {
        r->chosen = true;
        if (!*r->dev)
            hwdec_scan(r->dev, sizeof r->dev); /* its driver may have loaded after the player started */
        if (*r->dev && o->has_nv12 && !o->sw && !r->hw_failed)
            r->hw_on = hwdec_open(o, &r->hw, r->dev, r->w, r->h);
        if (!r->hw_on)
            r->sw_on = swdec_open(o, &r->sw);
        char buf[512], path[64];
        snprintf(buf, sizeof buf, "source=%s\ncodec=%s, %s\n", src, kind,
                 r->hw_on ? "hardware decoded" : r->sw_on ? "software decoded" : "cannot be decoded here");
        snprintf(path, sizeof path, RUN_DIR "/out%d.codec", o->n);
        write_file_atomic(path, buf);
        if (!r->hw_on && !r->sw_on)
            LOG("%s: output %d: no H.264 decoder (no hardware decoder, no libavcodec)", tag, o->n);
    }
    *shown = true;
    if (r->hw_on) {
        r->hw.aspect = (double)r->w / r->h;
        if (!hwdec_queue(o, &r->hw, NULL, 0, dp->au, dp->len, dp->key, sent, recv_us)) {
            hwdec_close(o, &r->hw); /* software decoding from the next keyframe */
            r->hw_on = r->chosen = false;
            r->hw_failed = true;
            dp->resync = true;
        }
    } else if (r->sw_on) {
        *shown = swdec_decode(o, &r->sw, dp->au, dp->len, sent, recv_us);
    }
    return r->hw_on || r->sw_on;
}
