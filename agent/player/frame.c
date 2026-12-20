/* Getting frames to an output: buffers to fill, posting, planar conversions. */
#include "frame.h"
#include "buffer.h"
#include "output.h"
#include "pacing.h"
#include "share.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

/* Receiver thread: a free video buffer of w x h fmt to write a frame into (state B_WRITING), or -1:
 * none free (drop the frame), a new buffer pool was requested, or no display. *too_big: frames
 * of this size can't be shown (not enough video memory). */
static int frame_begin(struct output *o, int w, int h, uint32_t fmt, bool *too_big)
{
    *too_big = false;
    pthread_mutex_lock(&o->lock);
    if (!o->usable) {
        pthread_mutex_unlock(&o->lock);
        return -1;
    }
    if (o->cant_display && o->pw == w && o->ph == h && o->pfmt == fmt) {
        pthread_mutex_unlock(&o->lock);
        *too_big = true;
        return -1;
    }
    if (o->pw != w || o->ph != h || o->pfmt != fmt) {
        if (!o->want_realloc || o->ww != w || o->wh != h || o->wfmt != fmt) {
            o->ww = w;
            o->wh = h;
            o->wfmt = fmt;
            o->want_realloc = true;
            o->want_splash = false;
        }
        pthread_mutex_unlock(&o->lock);
        wake();
        return -1;
    }
    int idx = -1;
    pthread_mutex_lock(&share_mu); /* buffers other outputs show are not written to */
    for (int b = 0; b < NBUF && idx < 0; b++)
        if (o->vstate[b] == B_FREE && !o->vuse[b])
            idx = b;
    if (idx < 0 && o->ready2 >= 0 && !o->vuse[o->ready2]) { /* replace the newest not-yet-shown frame */
        idx = o->ready2;
        o->ready2 = -1;
    } else if (idx < 0 && o->ready >= 0 && o->ready2 < 0 && !o->vuse[o->ready]) {
        idx = o->ready;
        o->ready = -1;
    }
    pthread_mutex_unlock(&share_mu);
    if (idx >= 0) {
        o->vstate[idx] = B_WRITING;
        o->want_splash = false;
    }
    pthread_mutex_unlock(&o->lock);
    return idx;
}

/* The frame in buffer idx is complete: next on screen. sent: NDI timestamp (100 ns UTC) or INT64_MAX. */
static void frame_end(struct output *o, int idx, double aspect, int64_t sent, uint64_t recv_us)
{
    pthread_mutex_lock(&o->lock);
    if (o->vstate[idx] == B_WRITING) {
        ready_push(o, idx);
        o->vaspect[idx] = aspect;
        o->vsent[idx] = sent;
        o->vrecv[idx] = recv_us;
        pace_note(o, idx);
    }
    pthread_mutex_unlock(&o->lock);
    wake();
    share_publish(o, idx);
}

/* Receiver thread: hand a frame to the display. Drops it if no buffer is free. */
bool post_frame(struct output *o, const NDIlib_video_frame_v2_t *v, uint64_t recv_us)
{
    uint32_t fmt;
    switch (v->FourCC) {
    case NDIlib_FourCC_video_type_UYVY:
    case NDIlib_FourCC_video_type_UYVA: /* alpha plane follows, ignored */
        fmt = o->has_uyvy ? DRM_FORMAT_UYVY : DRM_FORMAT_NV16; break;
    case NDIlib_FourCC_video_type_BGRA:
    case NDIlib_FourCC_video_type_BGRX:
        fmt = DRM_FORMAT_XRGB8888; break;
    case NDIlib_FourCC_video_type_RGBA:
    case NDIlib_FourCC_video_type_RGBX:
        fmt = DRM_FORMAT_XBGR8888; break;
    default:
        return true;
    }
    bool too_big;
    int idx = frame_begin(o, v->xres, v->yres, fmt, &too_big);
    if (idx < 0)
        return !too_big;
    struct buf *b = &o->vid[idx];
    for (int y = 0; y < v->yres; y++) {
        const uint8_t *src = v->p_data + (size_t)y * v->line_stride_in_bytes;
        uint8_t *dst = b->map + (size_t)y * b->pitch;
        if (fmt == DRM_FORMAT_NV16)
            uyvy_to_nv16(src, dst, b->map + b->uv_off + (size_t)y * b->pitch, v->xres);
        else
            memcpy(dst, src, (size_t)v->xres * (fmt == DRM_FORMAT_UYVY ? 2 : 4));
    }
    frame_end(o, idx, v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)v->xres / v->yres,
              frame_pts(v), recv_us);
    return true;
}

/* U and V rows -> one interleaved CbCr row (NV16 / NV12). n = chroma samples. */
static void uv_interleave(const uint8_t *u, const uint8_t *v, uint8_t *d, int n)
{
    int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; x + 16 <= n; x += 16) {
        uint8x16x2_t p = { { vld1q_u8(u + x), vld1q_u8(v + x) } };
        vst2q_u8(d + x * 2, p);
    }
#endif
    for (; x < n; x++) {
        d[x * 2] = u[x];
        d[x * 2 + 1] = v[x];
    }
}

/* Planar 4:2:2 row -> UYVY row. */
static void yuv422p_to_uyvy(const uint8_t *y, const uint8_t *u, const uint8_t *v, uint8_t *d, int w)
{
    int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; x + 32 <= w; x += 32) {
        uint8x16x2_t yy = vld2q_u8(y + x);
        uint8x16x4_t p = { { vld1q_u8(u + x / 2), yy.val[0], vld1q_u8(v + x / 2), yy.val[1] } };
        vst4q_u8(d + x * 2, p);
    }
#endif
    for (; x + 2 <= w; x += 2) {
        d[x * 2] = u[x / 2];
        d[x * 2 + 1] = y[x];
        d[x * 2 + 2] = v[x / 2];
        d[x * 2 + 3] = y[x + 1];
    }
}

/* Receiver thread: a planar 4:2:2 or 4:2:0 picture (this device's own capture input, or software-decoded
 * H.264); ys, cs: bytes per luma and chroma row. False if this display can't show it. */
bool post_planar(struct output *o, const uint8_t *y, const uint8_t *u, const uint8_t *v, int ys, int cs,
                        int w, int h, bool is420, int64_t sent, uint64_t recv_us)
{
    uint32_t fmt = is420 ? (o->has_nv12 ? DRM_FORMAT_NV12 : 0)
                         : (o->has_nv16 ? DRM_FORMAT_NV16 : o->has_uyvy ? DRM_FORMAT_UYVY : 0);
    if (!fmt)
        return false;
    bool too_big;
    int idx = frame_begin(o, w, h, fmt, &too_big);
    if (idx < 0)
        return !too_big;
    struct buf *b = &o->vid[idx];
    int cw = w / 2;
    for (int r = 0; r < h; r++) {
        const uint8_t *yr = y + (size_t)r * ys;
        uint8_t *dst = b->map + (size_t)r * b->pitch;
        if (fmt == DRM_FORMAT_UYVY) {
            yuv422p_to_uyvy(yr, u + (size_t)r * cs, v + (size_t)r * cs, dst, w);
            continue;
        }
        memcpy(dst, yr, (size_t)w);
        if (fmt == DRM_FORMAT_NV16)
            uv_interleave(u + (size_t)r * cs, v + (size_t)r * cs, b->map + b->uv_off + (size_t)r * b->pitch, cw);
        else if (!(r & 1))
            uv_interleave(u + (size_t)(r / 2) * cs, v + (size_t)(r / 2) * cs,
                          b->map + b->uv_off + (size_t)(r / 2) * b->pitch, cw);
    }
    frame_end(o, idx, (double)w / h, sent, recv_us);
    return true;
}

void request_splash(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    o->want_splash = true;
    ready_clear(o);
    pthread_mutex_unlock(&o->lock);
    wake();
}
