/* The mixer's pictures: composed for NDI and the multiview. */
#include "mix_compose.h"
#include "frame.h"
#include "mix_rx.h"
#include "mix_state.h"
#include "multiview.h"
#include "mv_text.h"
#include "ndi_out.h"
#include "overlay_blend.h"
#include "uyvy.h"

/* Received frame -> view's picture, kept in its aspect ratio (black bars). False: a pixel format not shown. */
bool mv_take(struct mv_view *vw, const NDIlib_video_frame_v2_t *v)
{
    uint32_t cc = (uint32_t)v->FourCC;
    bool uyvy = cc == NDIlib_FourCC_video_type_UYVY || cc == NDIlib_FourCC_video_type_UYVA;
    bool bgr = cc == NDIlib_FourCC_video_type_BGRA || cc == NDIlib_FourCC_video_type_BGRX;
    bool rgb = cc == NDIlib_FourCC_video_type_RGBA || cc == NDIlib_FourCC_video_type_RGBX;
    if ((!uyvy && !bgr && !rgb) || v->xres < 2 || v->yres < 2 || !vw->px)
        return false;
    double ar = v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)v->xres / v->yres;
    int dw = vw->w, dh = (int)lround(vw->w / ar);
    if (dh > vw->h) {
        dh = vw->h;
        dw = (int)lround(vw->h * ar);
    }
    dw &= ~1;
    if (dw < 2 || dh < 1)
        return false;
    int dx = ((vw->w - dw) / 2) & ~1, dy = (vw->h - dh) / 2;
    if (dw != vw->w || dh != vw->h)
        uyvy_fill(vw->px, vw->w * 2, 0, 0, vw->w, vw->h, MV_Y_BLACK, 128, 128);
    uint8_t *d = vw->px + (size_t)dy * vw->w * 2 + (size_t)dx * 2;
    if (uyvy)
        uyvy_scale(v->p_data, v->xres, v->yres, v->line_stride_in_bytes, d, dw, dh, vw->w * 2);
    else
        rgb_scale(v->p_data, v->xres, v->yres, v->line_stride_in_bytes, bgr, d, dw, dh, vw->w * 2);
    vw->has = vw->dirty = true;
    return true;
}

/* For mix_post: v as a 1920x1080 UYVY frame in buf (*out), or false: it already is one (or can't be shown). */
bool mix_uniform(const NDIlib_video_frame_v2_t *v, uint8_t *buf, NDIlib_video_frame_v2_t *out)
{
    uint32_t cc = (uint32_t)v->FourCC;
    if ((cc == NDIlib_FourCC_video_type_UYVY || cc == NDIlib_FourCC_video_type_UYVA) && v->xres == 1920 &&
        v->yres == 1080)
        return false;
    struct mv_view vw = { .w = 1920, .h = 1080, .px = buf };
    if (!mv_take(&vw, v))
        return false;
    *out = *v;
    out->xres = 1920;
    out->yres = 1080;
    out->FourCC = NDIlib_FourCC_video_type_UYVY;
    out->picture_aspect_ratio = 16.0f / 9.0f;
    out->frame_format_type = NDIlib_frame_format_type_progressive;
    out->p_data = buf;
    out->line_stride_in_bytes = 1920 * 2;
    out->p_metadata = NULL;
    return true;
}

/* The next picture of PROGRAM or PREVIEW (NDI output o): frame v (any format), or uyvy (1920x1080 UYVY), or black
 * (neither); with the overlay (oy, oa: 1920x1080, from mv_ovl_take) over it, if given. It is made once, in memory,
 * and goes to the screens os (n_os of them; received at us), to NDI for other devices, and made smaller to the
 * multiview's large view: the only way pictures get there, so it can't show anything else. force: a change (a cut,
 * BLANK): handed to NDI even while no one receives it. */
void mix_ndi_video(struct ndi_out *o, struct output **os, int n_os, const NDIlib_video_frame_v2_t *v, uint8_t *uyvy,
                   const uint8_t *oy, const uint8_t *oa, uint64_t us, bool force, uint64_t now)
{
    bool send = o->started && (force || ndi_out_wants(o, now));
    bool view = mix.big_on && o->mvb && (force || rate_ready(o->mv_due, now, MV_FPS));
    if (!send && !view && !n_os)
        return;
    uint8_t *b = send ? ndi_out_buf(o) : o->mvb;
    uint8_t *pic = b; /* the picture: in b, or (nothing over it, not sent) where it is */
    bool ovl = oy && oa;
    /* Only for the multiview: only the rows its view takes (uyvy_scale's), each made as in full. */
    bool rows = !send && !n_os && ovl;
    int n = 30, d = 1;
    if (uyvy || v) {
        uint8_t *u = uyvy ? uyvy : (uint8_t *)mix_uyvy(v, b); /* (only read, unless it is b) */
        if (!u)
            return;
        if (u == b || (!ovl && !send)) {
            pic = u;
        } else if (!rows) {
            memcpy(b, u, NDI_OUT_SZ);
        } else {
            for (int y = 0; y < MIX_BIG_H; y++) {
                size_t r = (size_t)((int64_t)y * 1080 / MIX_BIG_H) * 3840;
                memcpy(b + r, u + r, 3840);
            }
        }
        if (v) {
            n = v->frame_rate_N;
            d = v->frame_rate_D;
        }
    } else {
        uyvy_fill(b, 3840, 0, 0, 1920, 1080, 16, 128, 128);
    }
    if (ovl && !rows) {
        struct mv_view full = { .x = 0, .y = 0, .w = 1920, .h = 1080 };
        mv_ovl_blend(b, &full, oy, oa);
    } else if (ovl) {
        for (int y = 0; y < MIX_BIG_H; y++) {
            int r = (int)((int64_t)y * 1080 / MIX_BIG_H);
            struct mv_view row = { .x = 0, .y = r, .w = 1920, .h = 1 };
            mv_ovl_blend(b, &row, oy + (size_t)r * 3840, oa + (size_t)r * 1920);
        }
    }
    if (n_os) {
        NDIlib_video_frame_v2_t f = { .xres = 1920, .yres = 1080, .FourCC = NDIlib_FourCC_video_type_UYVY,
                                      .frame_rate_N = n, .frame_rate_D = d, .picture_aspect_ratio = 16.0f / 9.0f,
                                      .frame_format_type = NDIlib_frame_format_type_progressive, .p_data = pic,
                                      .line_stride_in_bytes = 3840, .timestamp = v ? v->timestamp : INT64_MAX };
        for (int i = 0; i < n_os; i++)
            post_frame(os[i], &f, us);
    }
    if (view) {
        int i = o == &mix.ndi[0] ? 1 : 0;
        pthread_mutex_lock(&mix.big_lock);
        uyvy_scale(pic, 1920, 1080, 3840, mix.big[i], MIX_BIG_W, MIX_BIG_H, MIX_BIG_W * 2);
        __atomic_add_fetch(&mix.big_seq[i], 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&mix.big_lock);
        rate_take(&o->mv_due, now, MV_FPS);
    }
    if (send)
        ndi_out_commit(o, n, d, now);
}

/* View vw onto the canvas: its picture, label bar, a note when it has no picture, its border. */
void mv_compose(uint8_t *cv, struct mv_view *vw, FT_Face f, bool big, const char *label, const char *note,
                       const uint8_t *border)
{
    for (int r = 0; r < vw->h; r++)
        memcpy(cv + (size_t)(vw->y + r) * MV_W * 2 + (size_t)vw->x * 2, vw->px + (size_t)r * vw->w * 2,
               (size_t)vw->w * 2);
    int bar = big ? 44 : 32, pad = big ? 14 : 10, bw = big ? 6 : 4;
    uyvy_shade(cv, MV_W * 2, vw->x, vw->y + vw->h - bar, vw->w, bar);
    mv_text_make(f, &vw->label, label, big ? 26 : 20, vw->w - 2 * pad - 2 * bw);
    mv_text_draw(cv, &vw->label, vw->x + bw + pad, vw->y + vw->h - bar + (bar - vw->label.h) / 2, 235);
    if (*note) {
        mv_text_make(f, &vw->note, note, big ? 32 : 22, vw->w - 2 * pad);
        mv_text_draw(cv, &vw->note, vw->x + (vw->w - vw->note.w) / 2, vw->y + (vw->h - bar - vw->note.h) / 2, 150);
    }
    uyvy_fill(cv, MV_W * 2, vw->x, vw->y, vw->w, bw, border[0], border[1], border[2]);
    uyvy_fill(cv, MV_W * 2, vw->x, vw->y + vw->h - bw, vw->w, bw, border[0], border[1], border[2]);
    uyvy_fill(cv, MV_W * 2, vw->x, vw->y, bw, vw->h, border[0], border[1], border[2]);
    uyvy_fill(cv, MV_W * 2, vw->x + vw->w - bw, vw->y, bw, vw->h, border[0], border[1], border[2]);
}
