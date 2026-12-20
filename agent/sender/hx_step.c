/* NDI|HX: encoding and sending a picture. */
#include "hx_step.h"
#include "capture_mode.h"
#include "deflicker.h"
#include "device.h"
#include "hwenc.h"
#include "hwenc_send.h"
#include "input.h"
#include "local_feed.h"
#include "ndi_frames.h"
#include "pipeline.h"
#include "rtp_out.h"
#include "rtp_send.h"
#include "srt_peer.h"
#include "srt_send.h"

#include <linux/videodev2.h>

/* NDI|HX: queue frame i (if any) to the encoder, then send what it has finished. Up to NOUT
 * frames are in the encoder at once; with nothing new to queue, wait up to wait_ms for output. */
void hx_step(struct pipeline *pl, int i, int wait_ms)
{
    struct hwenc *e = &pl->enc;
    if (i >= 0 && pl->send) {
        /* A new receiver can't start before a keyframe: send one now (NDI|HX: within 100 ms). The
         * SDK's own request is checked too, but it never fired with these compressed frames. (RTP
         * receivers join at the next regular keyframe, at most a second away.) */
        int conns = ndi->send_get_no_connections(pl->send, 0);
        if (conns > e->conns || (ndi_keyframe_required && ndi_keyframe_required(pl->send, &pl->pframe)) ||
            (pl->in->offer && srt_take_joined(&pl->in->s))) {
            enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1);
            e->forced++;
        }
        e->conns = conns;
    } else if (i >= 0 && pl->srt && srt_take_joined(&pl->in->s)) { /* the same for a new SRT receiver */
        enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 1);
        e->forced++;
    }
    if (i >= 0) {
        struct v4l2_plane p = { .bytesused = (uint32_t)e->in_len[i], .length = (uint32_t)e->in_len[i] };
        struct v4l2_buffer b = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                 .m.planes = &p, .length = 1 };
        pthread_mutex_lock(&pl->mu);
        int64_t t = pl->out_time[i];
        pthread_mutex_unlock(&pl->mu);
        b.timestamp.tv_sec = t / 10000000;
        b.timestamp.tv_usec = t % 10000000 / 10;
        if (xioctl(e->fd, VIDIOC_QBUF, &b)) {
            pthread_mutex_lock(&pl->mu);
            pl->ostate[i] = O_FREE;
            pthread_cond_broadcast(&pl->cv);
            pthread_mutex_unlock(&pl->mu);
        }
    }
    uint64_t until = now_ms() + (uint64_t)wait_ms;
    bool got = false;
    for (;;) {
        for (;;) { /* pictures the encoder is done with */
            struct v4l2_plane p = { 0 };
            struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                     .m.planes = &p, .length = 1 };
            if (xioctl(e->fd, VIDIOC_DQBUF, &b))
                break;
            pthread_mutex_lock(&pl->mu);
            pl->ostate[b.index] = O_FREE;
            pthread_cond_broadcast(&pl->cv);
            pthread_mutex_unlock(&pl->mu);
        }
        for (;;) {
            struct v4l2_plane p = { 0 };
            struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                     .m.planes = &p, .length = 1 };
            if (xioctl(e->fd, VIDIOC_DQBUF, &b))
                break;
            if (p.bytesused && b.index < ENC_OUT_BUFS) {
                int64_t tc = ((int64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec) * 10;
                const uint8_t *data = e->out_map[b.index] + p.data_offset;
                size_t len = p.bytesused - p.data_offset;
                bool key = b.flags & V4L2_BUF_FLAG_KEYFRAME;
                if (pl->rtp) {
                    rtp_send_video(&pl->in->r, data, len, tc ? tc : now_100ns());
                    e->keys += key;
                } else if (pl->srt) {
                    srt_send_video(&pl->in->s, data, len, tc ? tc : now_100ns(), key);
                    e->keys += key;
                } else {
                    hwenc_send(e, pl->send, &pl->m, data, len, key, tc ? tc : NDIlib_send_timecode_synthesize);
                    if (pl->in->offer) { /* NDI|HX: the very same pictures for PiNDI decoders over SRT */
                        srt_send_video(&pl->in->s, data, len, tc ? tc : now_100ns(), key);
                        pthread_mutex_lock(&pl->mu);
                        pl->alt_sent += srt_peers(&pl->in->s) > 0;
                        pthread_mutex_unlock(&pl->mu);
                    }
                }
                pthread_mutex_lock(&pl->mu);
                pl->ndi_sent++;
                pthread_mutex_unlock(&pl->mu);
                got = true;
            }
            xioctl(e->fd, VIDIOC_QBUF, &b);
        }
        int left = (int)(until - now_ms());
        if (got || left <= 0)
            return;
        struct pollfd pf = { .fd = e->fd, .events = POLLIN };
        poll(&pf, 1, left);
    }
}
