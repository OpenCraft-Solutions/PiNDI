/* A worker's raw frame (UYVY or YUYV): to planes for this device's display, to UYVY for NDI, evened out. */
#include "worker_job.h"
#include "deflicker.h"
#include "df_turn.h"
#include "pixel.h"

#include <linux/videodev2.h>

void worker_raw(struct worker_job *j)
{
    struct worker *wk = j->wk;
    struct pipeline *pl = j->pl;
    const struct mode *m = j->m;
    if (wk->len < (size_t)m->bpl * (m->h - 1) + (size_t)m->w * 2) {
        j->ok = false; /* a short (damaged) raw frame: its rows would be read past the end of the data */
        return;
    }
    bool uyvy = m->fourcc == V4L2_PIX_FMT_UYVY;
    uint8_t *base = j->base, *out = j->out;
    size_t ysz = j->ysz;
    if (pl->df) {
        df_stats(wk->src + (uyvy ? 1 : 0), 2, m->bpl, m->w, m->h, wk->df_mean);
        df_turn(wk, wk->df_mean);
        j->df_done = true;
    }
    if (j->local)
        for (int row = 0; row < m->h; row++)
            packed_to_422p(wk->src + (size_t)row * m->bpl, base + (size_t)row * m->w,
                           base + ysz + (size_t)row * m->w / 2, base + ysz * 3 / 2 + (size_t)row * m->w / 2, m->w,
                           uyvy);
    if (j->to_ndi)
        for (int row = 0; row < m->h; row++) {
            const uint8_t *src = wk->src + (size_t)row * m->bpl;
            uint8_t *dst = out + (size_t)row * pl->out_stride;
            if (uyvy)
                memcpy(dst, src, (size_t)m->w * 2);
            else
                yuyv_to_uyvy(src, dst, (size_t)m->w * 2);
        }
    if (wk->df_on)
        df_apply(pl->df, wk->df_gain, m->w, m->h, j->local ? base : NULL, j->local ? base + ysz : NULL,
                 j->local ? base + ysz * 3 / 2 : NULL, false, j->to_ndi ? out : NULL, pl->out_stride);
    j->f.FourCC = NDIlib_FourCC_video_type_UYVY;
    j->f.line_stride_in_bytes = pl->out_stride;
}
