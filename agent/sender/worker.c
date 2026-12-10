/* Decode workers: a captured frame to a picture. */
#include "worker.h"
#include "capture_mode.h"
#include "deflicker.h"
#include "df_turn.h"
#include "input.h"
#include "local_feed.h"
#include "ndi_frames.h"
#include "pipeline.h"
#include "pixel.h"
#include "thumb.h"

#include <linux/videodev2.h>
#include <turbojpeg.h>

static void worker_frame(struct worker *wk)
{
    struct pipeline *pl = wk->pl;
    struct input *in = pl->in;
    const struct mode *m = &pl->m;
    struct local_feed *lf = in->lf;
    uint64_t s = wk->seq;
    if (wk->len && thumb_due(in))
        thumb_frame(in, m, wk->src, wk->len);
    int slot = (int)(s % LOCAL_SLOTS);
    size_t ysz = (size_t)m->w * m->h;
    bool local = wk->local && lf && in->lf_frames;
    uint8_t *base = local ? in->lf_frames + (size_t)slot * lf->slot_size : wk->planes;
    wk->dark = false;
    if (local)
        STORE(lf->slot_seq[slot], 0);
    int ob = -1; /* NDI buffer for this frame: only if one is free (else the encoder is busy: skip NDI) */
    if (wk->ndi) {
        pthread_mutex_lock(&pl->mu);
        for (int i = 0; i < NOUT && ob < 0; i++)
            if (pl->ostate[i] == O_FREE) {
                ob = i;
                pl->ostate[i] = O_FILLING;
            }
        pthread_mutex_unlock(&pl->mu);
    }
    bool to_ndi = ob >= 0;
    uint8_t *out = to_ndi ? pl->out[ob] : NULL;
    NDIlib_video_frame_v2_t f = {
        .xres = m->w, .yres = m->h,
        .frame_rate_N = (int)m->den, .frame_rate_D = (int)m->num,
        .picture_aspect_ratio = 0,
        .frame_format_type = NDIlib_frame_format_type_progressive,
        /* When the picture was captured: receivers pace frames by it (PINDI_OUT<n>_PACING). */
        .timecode = wk->time ? wk->time : NDIlib_send_timecode_synthesize,
        .p_data = out,
    };
    bool ok = true, planar_ok = true, df_done = false;
    uint32_t fmt = LOCAL_422P;
    bool skip = !to_ndi && !local;
    if (skip) {
        /* Nobody takes this frame: the encoder is still busy (the Pi 3/4 H.264 encoder manages about
         * 1080p30, so half of a 60 fps card's frames) and there is no local display. Don't decode it. */
    } else if (m->fourcc == V4L2_PIX_FMT_MJPEG) {
        int jw, jh, sub, cs, rc = -1;
        if (!wk->len || tjDecompressHeader3(wk->tj, wk->src, wk->len, &jw, &jh, &sub, &cs) || jw != m->w ||
            jh != m->h) {
            ok = false;
        } else if (sub == TJSAMP_420 || sub == TJSAMP_422) {
            int ch = sub == TJSAMP_420 ? m->h / 2 : m->h;
            unsigned char *dst[3] = { base, base + ysz, base + ysz + (size_t)m->w / 2 * ch };
            int strides[3] = { m->w, m->w / 2, m->w / 2 };
            rc = tjDecompressToYUVPlanes(wk->tj, wk->src, wk->len, dst, m->w, strides, m->h, TJFLAG_FASTDCT);
            fmt = sub == TJSAMP_420 ? LOCAL_420P : LOCAL_422P;
            if (!in->video_range) {
                full_to_video(dst[0], ysz, false);
                full_to_video(dst[1], (size_t)m->w / 2 * ch * 2, true); /* U and V are adjacent */
            }
        } else if (to_ndi && !pl->hx) {
            /* Other subsampling: RGB for NDI only (not for the H.264 encoder). */
            planar_ok = false;
            rc = tjDecompress2(wk->tj, wk->src, wk->len, out, m->w, m->w * 4, m->h, TJPF_BGRX, TJFLAG_FASTDCT);
            f.FourCC = NDIlib_FourCC_video_type_BGRX;
            f.line_stride_in_bytes = m->w * 4;
        } else {
            planar_ok = false;
            rc = 0; /* nothing to do with this one */
        }
        if (ok) {
            /* Warnings usually mean a truncated frame (grey/garbage band = visible flicker), so those
             * are dropped - unless the device warns on nearly every frame: then it's a harmless quirk. */
            bool warn = rc && tjGetErrorCode(wk->tj) == TJERR_WARNING;
            ok = !rc || (warn && wk->warn_rate > 0.8);
            wk->warn_rate = wk->warn_rate * 0.95 + (warn ? 0.05 : 0);
        }
        if (pl->df) { /* evened out here: this device's own display and every codec get the same picture */
            bool use = ok && planar_ok;
            if (use)
                df_stats(base, 1, m->w, m->w, m->h, wk->df_mean);
            df_turn(wk, use ? wk->df_mean : NULL);
            df_done = true;
            if (wk->df_on) {
                size_t csz = (size_t)m->w / 2 * (fmt == LOCAL_420P ? m->h / 2 : m->h);
                df_apply(pl->df, wk->df_gain, m->w, m->h, base, base + ysz, base + ysz + csz, fmt == LOCAL_420P,
                         NULL, 0);
            }
        }
        if (ok && planar_ok) {
            /* How dark the picture is (a sparse sample of the luma): a black picture together with silence
             * is a break in the programme (e.g. before an ad), not an audio fault - logged at publishing. */
            unsigned sum = 0, mx = 0, n = 0;
            for (int row = m->h / 32; row < m->h; row += m->h / 16)
                for (int x = 16; x < m->w; x += 64, n++) {
                    unsigned l = base[(size_t)row * m->w + x];
                    sum += l;
                    mx = l > mx ? l : mx;
                }
            wk->dark = n && sum / n < 24 && mx < 48;
        }
        if (ok && planar_ok && to_ndi) {
            if (fmt == LOCAL_420P && !pl->hx) { /* NDI's I420 is this very layout */
                memcpy(out, base, ysz * 3 / 2);
                f.FourCC = NDIlib_FourCC_video_type_I420;
                f.line_stride_in_bytes = m->w;
            } else { /* UYVY (for SpeedHQ, or the H.264 encoder's input) */
                bool c420 = fmt == LOCAL_420P;
                const uint8_t *y = base, *u = base + ysz, *v = base + ysz + ysz / (c420 ? 4 : 2);
                for (int row = 0; row < m->h; row++) {
                    size_t cr = (size_t)(c420 ? row / 2 : row) * m->w / 2;
                    yuv422p_to_uyvy(y + (size_t)row * m->w, u + cr, v + cr, out + (size_t)row * pl->out_stride, m->w);
                }
                f.FourCC = NDIlib_FourCC_video_type_UYVY;
                f.line_stride_in_bytes = pl->out_stride;
            }
        }
    } else if (wk->len < (size_t)m->bpl * (m->h - 1) + (size_t)m->w * 2) {
        ok = false; /* a short (damaged) raw frame: its rows would be read past the end of the data */
    } else {
        bool uyvy = m->fourcc == V4L2_PIX_FMT_UYVY;
        if (pl->df) {
            df_stats(wk->src + (uyvy ? 1 : 0), 2, m->bpl, m->w, m->h, wk->df_mean);
            df_turn(wk, wk->df_mean);
            df_done = true;
        }
        if (local)
            for (int row = 0; row < m->h; row++)
                packed_to_422p(wk->src + (size_t)row * m->bpl, base + (size_t)row * m->w,
                               base + ysz + (size_t)row * m->w / 2, base + ysz * 3 / 2 + (size_t)row * m->w / 2,
                               m->w, uyvy);
        if (to_ndi)
            for (int row = 0; row < m->h; row++) {
                const uint8_t *src = wk->src + (size_t)row * m->bpl;
                uint8_t *dst = out + (size_t)row * pl->out_stride;
                if (uyvy)
                    memcpy(dst, src, (size_t)m->w * 2);
                else
                    yuyv_to_uyvy(src, dst, (size_t)m->w * 2);
            }
        if (wk->df_on)
            df_apply(pl->df, wk->df_gain, m->w, m->h, local ? base : NULL, local ? base + ysz : NULL,
                     local ? base + ysz * 3 / 2 : NULL, false, to_ndi ? out : NULL, pl->out_stride);
        f.FourCC = NDIlib_FourCC_video_type_UYVY;
        f.line_stride_in_bytes = pl->out_stride;
    }
    if (!df_done)
        df_turn(wk, NULL); /* not decoded: its turn all the same, or the next frame would wait for it */

    /* Publish in order. */
    pthread_mutex_lock(&pl->mu);
    while (pl->next != s && !pl->quit)
        pthread_cond_wait(&pl->cv, &pl->mu);
    if (ok && planar_ok) {
        if (wk->dark && !pl->black_since) {
            pl->black_since = wk->time;
        } else if (!wk->dark && pl->black_since) {
            double secs = (wk->time - pl->black_since) / 1e7;
            if (secs >= 0.5)
                LOG("input %d: video: picture black for %.2f s", in->n, secs);
            pl->black_since = 0;
        }
    }
    if (ok) {
        if (local && planar_ok) {
            lf->slot_time[slot] = wk->time;
            lf->fmt = fmt;
            STORE(lf->slot_seq[slot], s);
            STORE(lf->seq, s);
        }
        if (to_ndi) { /* newest for the encoder; an older one still waiting is dropped */
            if (pl->pending >= 0)
                pl->ostate[pl->pending] = O_FREE;
            pl->pending = ob;
            pl->ostate[ob] = O_PENDING;
            pl->out_time[ob] = wk->time;
            pl->pframe = f;
            ob = -1;
        }
        pl->frames += !skip;
    } else {
        pl->damaged++;
    }
    if (ob >= 0)
        pl->ostate[ob] = O_FREE;
    pl->next = s + 1;
    wk->busy = false;
    pthread_cond_broadcast(&pl->cv);
    pthread_mutex_unlock(&pl->mu);
}

void *worker_thread(void *arg)
{
    struct worker *wk = arg;
    struct pipeline *pl = wk->pl;
    for (;;) {
        pthread_mutex_lock(&pl->mu);
        while (!pl->quit && !wk->busy)
            pthread_cond_wait(&pl->cv, &pl->mu);
        bool quit = pl->quit;
        pthread_mutex_unlock(&pl->mu);
        if (quit)
            break;
        worker_frame(wk);
    }
    return NULL;
}

/* Wait until every frame handed out so far is published (NDI may then be flushed or sent to directly). */
void pipeline_drain(struct pipeline *pl, uint64_t next_seq)
{
    pthread_mutex_lock(&pl->mu);
    while (pl->next < next_seq)
        pthread_cond_wait(&pl->cv, &pl->mu);
    pthread_mutex_unlock(&pl->mu);
}
