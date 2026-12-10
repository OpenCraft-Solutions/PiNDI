/* RTP and SRT outputs: encoding and sending a picture. */
#include "alt_send.h"
#include "capture_mode.h"
#include "deflicker.h"
#include "device.h"
#include "hwenc.h"
#include "input.h"
#include "local_feed.h"
#include "ndi_frames.h"
#include "pipeline.h"
#include "pixel.h"
#include "rtp_out.h"
#include "srt_peer.h"
#include "srt_send.h"

#include <linux/videodev2.h>

/* The offer's encoder: take back the pictures it is done with and send what it has finished. */
void alt_drain(struct pipeline *pl)
{
    struct hwenc *e = &pl->alt;
    for (;;) {
        struct v4l2_plane p = { 0 };
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                 .m.planes = &p, .length = 1 };
        if (xioctl(e->fd, VIDIOC_DQBUF, &b))
            break;
        if (b.index < NOUT)
            pl->alt_busy[b.index] = false;
    }
    for (;;) {
        struct v4l2_plane p = { 0 };
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                 .m.planes = &p, .length = 1 };
        if (xioctl(e->fd, VIDIOC_DQBUF, &b))
            break;
        if (p.bytesused > p.data_offset && b.index < ENC_OUT_BUFS) {
            int64_t tc = ((int64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec) * 10;
            bool key = b.flags & V4L2_BUF_FLAG_KEYFRAME;
            srt_send_video(&pl->in->s, e->out_map[b.index] + p.data_offset, p.bytesused - p.data_offset,
                           tc ? tc : now_100ns(), key);
            e->keys += key;
            pthread_mutex_lock(&pl->mu);
            pl->alt_sent++;
            pthread_mutex_unlock(&pl->mu);
        }
        xioctl(e->fd, VIDIOC_QBUF, &b);
    }
}

/* The offer for a SpeedHQ input (ndi_thread, before NDI is given frame i; i < 0: no new frame). The
 * encoder is opened when the first PiNDI decoder calls, and closed 10 s after the last has gone. */
void alt_step(struct pipeline *pl, int i, const NDIlib_video_frame_v2_t *f)
{
    struct input *in = pl->in;
    struct hwenc *e = &pl->alt;
    uint64_t now = now_ms();
    if (!srt_peers(&in->s)) {
        if (pl->alt_on)
            alt_drain(pl);
        if (pl->alt_on && now - pl->alt_last_ms > 10000) {
            hwenc_close(e);
            pl->alt_on = false;
            LOG("input %d: no PiNDI decoder takes H.264 over SRT any more: its encoder is closed", in->n);
        }
        return;
    }
    pl->alt_last_ms = now;
    if (!pl->alt_on) {
        if (now < pl->alt_retry_ms)
            return;
        struct mode am = pl->m;
        pl->alt_div = (double)am.den / am.num > 31 ? 2 : 1;
        am.num *= (uint32_t)pl->alt_div;
        am.fps /= pl->alt_div;
        if (!(pl->alt_on = hwenc_open(e, &am, NULL, "H.264 over SRT for PiNDI decoders", in->n, in->kbps))) {
            pl->alt_retry_ms = now + 30000;
            return;
        }
        memset(pl->alt_busy, 0, sizeof pl->alt_busy);
        srt_take_joined(&in->s); /* a new encoder starts with a keyframe */
    }
    alt_drain(pl);
    if (i < 0 || !f || pl->alt_n++ % (uint64_t)pl->alt_div)
        return;
    int k = -1;
    for (int j = 0; j < NOUT && k < 0; j++)
        if (!pl->alt_busy[j] && e->in_map[j])
            k = j;
    if (k < 0)
        return; /* the encoder is behind: this frame is not encoded */
    const struct mode *m = &pl->m;
    const uint8_t *src = f->p_data;
    uint8_t *dst = e->in_map[k];
    if (f->FourCC == NDIlib_FourCC_video_type_UYVY) {
        for (int row = 0; row < m->h; row++)
            memcpy(dst + (size_t)row * e->bpl, src + (size_t)row * f->line_stride_in_bytes, (size_t)m->w * 2);
    } else if (f->FourCC == NDIlib_FourCC_video_type_I420) {
        size_t ysz = (size_t)m->w * m->h;
        for (int row = 0; row < m->h; row++) {
            size_t cr = (size_t)(row / 2) * m->w / 2;
            yuv422p_to_uyvy(src + (size_t)row * m->w, src + ysz + cr, src + ysz + ysz / 4 + cr,
                            dst + (size_t)row * e->bpl, m->w);
        }
    } else {
        return; /* BGRX (an odd JPEG): not for the encoder */
    }
    if (srt_take_joined(&in->s)) { /* a decoder can't start before a keyframe */
        enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1);
        e->forced++;
    }
    struct v4l2_plane p = { .bytesused = (uint32_t)e->in_len[k], .length = (uint32_t)e->in_len[k] };
    struct v4l2_buffer b = { .index = (uint32_t)k, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
                             .memory = V4L2_MEMORY_MMAP, .m.planes = &p, .length = 1 };
    pthread_mutex_lock(&pl->mu);
    int64_t t = pl->out_time[i];
    pthread_mutex_unlock(&pl->mu);
    b.timestamp.tv_sec = t / 10000000;
    b.timestamp.tv_usec = t % 10000000 / 10;
    if (!xioctl(e->fd, VIDIOC_QBUF, &b))
        pl->alt_busy[k] = true;
}
