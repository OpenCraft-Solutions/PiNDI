/* A worker's MJPEG frame: decoded to planar YUV (or RGB for NDI), evened out, and made ready for NDI. */
#include "worker_job.h"
#include "deflicker.h"
#include "df_turn.h"
#include "input.h"
#include "local_feed.h"
#include "pixel.h"

#include <turbojpeg.h>

/* Decoded into j->base (4:2:0 or 4:2:2 planes), or to RGB for NDI only. */
static void worker_jpeg_decode(struct worker_job *j)
{
    struct worker *wk = j->wk;
    const struct mode *m = j->m;
    int jw, jh, sub, cs, rc = -1;
    if (!wk->len || tjDecompressHeader3(wk->tj, wk->src, wk->len, &jw, &jh, &sub, &cs) || jw != m->w || jh != m->h) {
        j->ok = false;
    } else if (sub == TJSAMP_420 || sub == TJSAMP_422) {
        int ch = sub == TJSAMP_420 ? m->h / 2 : m->h;
        unsigned char *dst[3] = { j->base, j->base + j->ysz, j->base + j->ysz + (size_t)m->w / 2 * ch };
        int strides[3] = { m->w, m->w / 2, m->w / 2 };
        rc = tjDecompressToYUVPlanes(wk->tj, wk->src, wk->len, dst, m->w, strides, m->h, TJFLAG_FASTDCT);
        j->fmt = sub == TJSAMP_420 ? LOCAL_420P : LOCAL_422P;
        if (!j->in->video_range) {
            full_to_video(dst[0], j->ysz, false);
            full_to_video(dst[1], (size_t)m->w / 2 * ch * 2, true); /* U and V are adjacent */
        }
    } else if (j->to_ndi && !j->pl->hx) {
        /* Other subsampling: RGB for NDI only (not for the H.264 encoder). */
        j->planar_ok = false;
        rc = tjDecompress2(wk->tj, wk->src, wk->len, j->out, m->w, m->w * 4, m->h, TJPF_BGRX, TJFLAG_FASTDCT);
        j->f.FourCC = NDIlib_FourCC_video_type_BGRX;
        j->f.line_stride_in_bytes = m->w * 4;
    } else {
        j->planar_ok = false;
        rc = 0; /* nothing to do with this one */
    }
    if (j->ok) {
        /* Warnings usually mean a truncated frame (grey/garbage band = visible flicker), so those
         * are dropped - unless the device warns on nearly every frame: then it's a harmless quirk. */
        bool warn = rc && tjGetErrorCode(wk->tj) == TJERR_WARNING;
        j->ok = !rc || (warn && wk->warn_rate > 0.8);
        wk->warn_rate = wk->warn_rate * 0.95 + (warn ? 0.05 : 0);
    }
}

/* Evened out here: this device's own display and every codec get the same picture. */
static void worker_jpeg_deflicker(struct worker_job *j)
{
    struct worker *wk = j->wk;
    const struct mode *m = j->m;
    bool use = j->ok && j->planar_ok;
    if (use)
        df_stats(j->base, 1, m->w, m->w, m->h, wk->df_mean);
    df_turn(wk, use ? wk->df_mean : NULL);
    j->df_done = true;
    if (wk->df_on) {
        size_t csz = (size_t)m->w / 2 * (j->fmt == LOCAL_420P ? m->h / 2 : m->h);
        df_apply(j->pl->df, wk->df_gain, m->w, m->h, j->base, j->base + j->ysz, j->base + j->ysz + csz,
                 j->fmt == LOCAL_420P, NULL, 0);
    }
}

/* How dark the picture is (a sparse sample of the luma): a black picture together with silence
 * is a break in the programme (e.g. before an ad), not an audio fault - logged at publishing. */
static void worker_jpeg_dark(struct worker_job *j)
{
    const struct mode *m = j->m;
    unsigned sum = 0, mx = 0, n = 0;
    for (int row = m->h / 32; row < m->h; row += m->h / 16)
        for (int x = 16; x < m->w; x += 64, n++) {
            unsigned l = j->base[(size_t)row * m->w + x];
            sum += l;
            mx = l > mx ? l : mx;
        }
    j->wk->dark = n && sum / n < 24 && mx < 48;
}

/* The planes to NDI's buffer: as they are (I420), or UYVY (for SpeedHQ, or the H.264 encoder's input). */
static void worker_jpeg_to_ndi(struct worker_job *j)
{
    const struct mode *m = j->m;
    struct pipeline *pl = j->pl;
    if (j->fmt == LOCAL_420P && !pl->hx) { /* NDI's I420 is this very layout */
        memcpy(j->out, j->base, j->ysz * 3 / 2);
        j->f.FourCC = NDIlib_FourCC_video_type_I420;
        j->f.line_stride_in_bytes = m->w;
        return;
    }
    bool c420 = j->fmt == LOCAL_420P;
    const uint8_t *y = j->base, *u = j->base + j->ysz, *v = j->base + j->ysz + j->ysz / (c420 ? 4 : 2);
    for (int row = 0; row < m->h; row++) {
        size_t cr = (size_t)(c420 ? row / 2 : row) * m->w / 2;
        yuv422p_to_uyvy(y + (size_t)row * m->w, u + cr, v + cr, j->out + (size_t)row * pl->out_stride, m->w);
    }
    j->f.FourCC = NDIlib_FourCC_video_type_UYVY;
    j->f.line_stride_in_bytes = pl->out_stride;
}

void worker_mjpeg(struct worker_job *j)
{
    worker_jpeg_decode(j);
    if (j->pl->df)
        worker_jpeg_deflicker(j);
    if (j->ok && j->planar_ok)
        worker_jpeg_dark(j);
    if (j->ok && j->planar_ok && j->to_ndi)
        worker_jpeg_to_ndi(j);
}
