/* Feeding the hardware decoder and taking its pictures. */
#include "hwdec_stream.h"
#include "hwdec.h"
#include "hwdec_capture.h"
#include "output.h"
#include "pacing.h"
#include "share.h"

#include <linux/videodev2.h>

/* Events, finished input buffers and decoded pictures; waits up to wait_ms for a picture. */
void hwdec_poll(struct output *o, struct hwdec *d, int wait_ms)
{
    uint64_t until = now_ms() + wait_ms;
    for (;;) {
        struct v4l2_event ev;
        while (!xioctl(d->fd, VIDIOC_DQEVENT, &ev))
            if (ev.type == V4L2_EVENT_SOURCE_CHANGE) {
                struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
                struct v4l2_selection sel = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE };
                if (xioctl(d->fd, VIDIOC_G_FMT, &f))
                    continue;
                d->cw = f.fmt.pix_mp.width;
                d->ch = f.fmt.pix_mp.height;
                d->vw = d->cw;
                d->vh = d->ch;
                if (!xioctl(d->fd, VIDIOC_G_SELECTION, &sel) && sel.r.width && sel.r.height) {
                    d->vw = sel.r.width;
                    d->vh = sel.r.height;
                }
                LOG("video: output %d: decoder: %dx%d (coded %dx%d)", o->n, d->vw, d->vh, d->cw, d->ch);
                hwdec_cap_stop(o, d);
                d->want_cap = true;
            }
        if (d->want_cap && hwdec_cap_start(o, d)) {
            d->need_key = true; /* the frames since the format change were not decoded */
        }
        hwdec_refill(o, d);

        for (;;) { /* input buffers the decoder is done with */
            struct v4l2_plane pl = { 0 };
            struct v4l2_buffer vb = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
                                      .m.planes = &pl, .length = 1 };
            if (xioctl(d->fd, VIDIOC_DQBUF, &vb))
                break;
            d->in[vb.index].queued = false;
        }
        bool got = false;
        while (d->cap_on) { /* decoded pictures */
            struct v4l2_plane pl = { 0 };
            struct v4l2_buffer vb = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_DMABUF,
                                      .m.planes = &pl, .length = 1 };
            if (xioctl(d->fd, VIDIOC_DQBUF, &vb))
                break;
            int idx = vb.index;
            bool ok = !(vb.flags & V4L2_BUF_FLAG_ERROR) && pl.bytesused > 0 && idx < NBUF;
            uint32_t m = (uint32_t)vb.timestamp.tv_usec % 16;
            pthread_mutex_lock(&o->lock);
            if (idx < NBUF && o->vstate[idx] == B_WRITING) {
                if (ok) {
                    ready_push(o, idx);
                    o->vaspect[idx] = d->aspect > 0 ? d->aspect : (double)d->vw / d->vh;
                    o->vsent[idx] = d->meta[m].sent;
                    o->vrecv[idx] = d->meta[m].recv;
                    pace_note(o, idx);
                    o->want_splash = false;
                } else {
                    o->vstate[idx] = B_FREE;
                }
            }
            pthread_mutex_unlock(&o->lock);
            if (ok) {
                d->decoded++;
                got = true;
                wake();
                share_publish(o, idx);
            }
            hwdec_refill(o, d);
        }
        if (got || now_ms() >= until)
            return;
        struct pollfd p = { .fd = d->fd, .events = POLLIN | POLLPRI };
        int left = (int)(until - now_ms());
        if (poll(&p, 1, left > 0 ? left : 0) <= 0)
            return;
    }
}

/* One H.264 picture (Annex B): pre (parameter sets, may be empty), then data. sent: its capture time
 * (100 ns UTC) or INT64_MAX. False: the decoder failed. */
bool hwdec_queue(struct output *o, struct hwdec *d, const uint8_t *pre, size_t pre_len, const uint8_t *data,
                        size_t len, bool key, int64_t sent, uint64_t recv_us)
{
    pthread_mutex_lock(&o->lock);
    bool usable = o->usable && !o->cant_display;
    pthread_mutex_unlock(&o->lock);
    if (!usable) {
        hwdec_cap_stop(o, d); /* the output is going away or being reallocated */
        if (d->cw)
            d->want_cap = true;
        d->need_key = true;
        return true;
    }
    if (d->need_key && !key)
        return true;
    int i = 0;
    while (i < HW_IN_BUFS && (d->in[i].queued || !d->in[i].map))
        i++;
    if (i == HW_IN_BUFS || pre_len + len > d->in[i].len) {
        d->need_key = true; /* decoder busy: drop, and restart cleanly at the next keyframe */
        return true;
    }
    if (pre_len)
        memcpy(d->in[i].map, pre, pre_len);
    memcpy(d->in[i].map + pre_len, data, len);
    len += pre_len;
    uint32_t m = d->seq++ % 16;
    d->meta[m].sent = sent;
    d->meta[m].recv = recv_us;
    struct v4l2_plane pl = { .bytesused = (uint32_t)len, .length = (uint32_t)d->in[i].len };
    struct v4l2_buffer vb = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP,
                              .m.planes = &pl, .length = 1 };
    vb.timestamp.tv_usec = m;
    if (xioctl(d->fd, VIDIOC_QBUF, &vb)) {
        LOG("video: output %d: decoder input: %s", o->n, strerror(errno));
        return false;
    }
    d->in[i].queued = true;
    d->need_key = false;
    d->fed++;
    return true;
}

/* One compressed H.264 frame from NDI. False: the decoder failed (fall back to the NDI library). */
bool hwdec_feed(struct output *o, struct hwdec *d, const NDIlib_video_frame_v2_t *v, uint64_t recv_us)
{
    const struct ndi_packet *pk = (const struct ndi_packet *)v->p_data;
    /* version is the header's size: 44 bytes (sizeof here is 48, padded to 8 for the int64s). */
    const int32_t hdr = (int32_t)(offsetof(struct ndi_packet, extra_data_size) + sizeof pk->extra_data_size);
    if (!v->p_data || v->data_size_in_bytes < hdr || pk->version < hdr ||
        (int64_t)pk->version + pk->data_size + pk->extra_data_size > v->data_size_in_bytes)
        return true;
    bool key = pk->flags & 1;
    d->aspect = v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)v->xres / v->yres;
    const uint8_t *data = (const uint8_t *)pk + pk->version;
    /* On keyframes the parameter sets (SPS/PPS, the extra data after the frame) go first. */
    return hwdec_queue(o, d, data + pk->data_size, key ? pk->extra_data_size : 0, data, pk->data_size, key,
                       frame_pts(v), recv_us);
}
