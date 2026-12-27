/* Starting the pipeline for a capture device: the encoder (RTP, SRT, NDI|HX), deflicker, the NDI and worker
 * threads. */
#include "cap.h"
#include "deflicker.h"
#include "device.h"
#include "hwenc.h"
#include "input.h"
#include "ndi_frames.h"
#include "ndi_send.h"
#include "srt.h"
#include "status.h"
#include "worker.h"

#include <turbojpeg.h>

/* H.264 from the hardware encoder for RTP, SRT and NDI|HX: s->why says why an RTP or SRT input sends nothing. */
void cap_encoder(struct cap *s)
{
    struct input *in = s->in;
    struct pipeline *pl = &s->pl;
    struct mode *m = &s->m;
    if (in->rtp || in->srt) {
        const char *what = in->rtp ? "H.264 RTP" : "H.264 SRT";
        if (in->rtp && in->r.fps != (double)m->den / m->num) { /* the SDP gives the frame rate: write it again */
            in->r.fps = (double)m->den / m->num;
            in->r.sps_len = 0;
        }
        if (!*enc_dev)
            s->why = in->rtp ? "not sent: H.264 RTP needs the hardware H.264 encoder of a Pi 3 or 4"
                             : "not sent: H.264 SRT needs the hardware H.264 encoder of a Pi 3 or 4";
        else if (in->rtp && in->r.fd < 0)
            s->why = "not sent: the RTP destination is not a valid address and port";
        else if (in->srt && !in->s.thr_on)
            s->why = in->s.state;
        else if (!(pl->hx = hwenc_open(&pl->enc, m, NULL, what, in->n, in->kbps)))
            s->why = "not sent: the hardware H.264 encoder failed (see the log)";
        pl->rtp = pl->hx && in->rtp;
        pl->srt = pl->hx && in->srt;
        if (s->why)
            LOG("input %d: %s", in->n, s->why);
    } else if (in->hx && !*enc_dev) {
        LOG("input %d: NDI|HX needs the Pi's hardware H.264 encoder (none here) - sending Full NDI", in->n);
    } else if (in->hx && !ndi_target_bit_rate) {
        LOG("input %d: NDI|HX needs the NDI Advanced SDK - sending Full NDI", in->n);
    } else if (in->hx) {
        pl->hx = hwenc_open(&pl->enc, m, s->send, "NDI|HX", in->n, 0);
    }
}

static void cap_deflicker(struct cap *s)
{
    struct input *in = s->in;
    struct pipeline *pl = &s->pl;
    if (in->deflicker_ms) {
        pl->df = df_new(&s->m, in->deflicker_ms, in->deflicker_strength);
        if (pl->df)
            LOG("input %d: deflicker (%s): each block's brightness averaged over %d frames", in->n,
                df_strengths[in->deflicker_strength].name, pl->df->win);
        else
            LOG("input %d: deflicker: not for a %dx%d picture", in->n, s->m.w, s->m.h);
    }
    set_picture_status(in, !in->deflicker_ms ? "" : pl->df ? "deflicker on" : "deflicker: not for this picture size");
}

static void cap_started_log(struct cap *s)
{
    struct input *in = s->in;
    int nw = s->pl.nw;
    if (in->rtp)
        LOG("input %d: %s from %s as H.264 RTP to %s (%d decoding thread%s)", in->n, s->mode_desc, in->device,
            in->rtp_dest, nw, nw == 1 ? "" : "s");
    else if (in->srt)
        LOG("input %d: %s from %s as H.264 SRT, %s (%d decoding thread%s)", in->n, s->mode_desc, in->device,
            in->s.shown, nw, nw == 1 ? "" : "s");
    else
        LOG("input %d: %s from %s as NDI%s \"%s\" (%d decoding thread%s)", in->n, s->mode_desc, in->device,
            s->pl.hx ? "|HX" : "", in->name, nw, nw == 1 ? "" : "s");
    status(in, "starting", s->mode_desc, 0, 0, 0);
}

/* The output buffers, the NDI thread and the workers (MJPEG at 720p and more: 2, or 3 with the encoder). */
bool cap_pipeline(struct cap *s)
{
    struct pipeline *pl = &s->pl;
    struct mode *m = &s->m;
    pl->m = *m;
    cap_encoder(s);
    pl->out_stride = pl->hx ? pl->enc.bpl : m->w * 2;
    cap_deflicker(s);
    pl->nw = m->fourcc == V4L2_PIX_FMT_MJPEG && m->w * m->h >= 1280 * 720 ? (pl->hx ? 3 : 2) : 1;
    for (int i = 0; i < NOUT; i++)
        if (!(pl->out[i] = pl->hx ? pl->enc.in_map[i] : malloc((size_t)m->w * m->h * 4)))
            return false;
    if (pthread_create(&pl->ndi_thr, NULL, ndi_thread, pl))
        return false;
    s->ndi_started = true;
    for (int i = 0; i < pl->nw; i++) {
        struct worker *wk = &pl->w[i];
        wk->pl = pl;
        wk->planes = malloc((size_t)m->w * m->h * 2);
        if (m->fourcc == V4L2_PIX_FMT_MJPEG)
            wk->tj = tjInitDecompress();
        if (!wk->planes || (m->fourcc == V4L2_PIX_FMT_MJPEG && !wk->tj) ||
            pthread_create(&wk->thr, NULL, worker_thread, wk))
            return false;
        s->started++;
    }
    cap_started_log(s);
    return true;
}
