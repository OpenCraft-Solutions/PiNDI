/* The hardware decoder's capture (picture) side. */
#include "hwdec_capture.h"
#include "buffer.h"
#include "hwdec.h"
#include "output.h"
#include "share.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <linux/videodev2.h>

/* The decoder found the stream's size: get NV12 buffers of that size from the main thread, then
 * hand them to the decoder. Returns false while still waiting for the buffers. */
bool hwdec_cap_start(struct output *o, struct hwdec *d)
{
    pthread_mutex_lock(&o->lock);
    bool fits = o->usable && !o->want_realloc && o->pfmt == DRM_FORMAT_NV12 && o->pw == d->vw && o->ph == d->vh;
    bool idle = fits;
    for (int b = 0; b < NBUF && fits; b++)
        idle &= o->vstate[b] == B_FREE || o->vstate[b] == B_SCANOUT || o->vstate[b] == B_QUEUED ||
                o->vstate[b] == B_READY;
    if (!fits && o->usable && !o->cant_display &&
        (!o->want_realloc || o->ww != d->vw || o->wh != d->vh || o->wfmt != DRM_FORMAT_NV12)) {
        o->ww = d->vw;
        o->wh = d->vh;
        o->wfmt = DRM_FORMAT_NV12;
        o->want_realloc = true;
        o->want_splash = false;
    }
    uint32_t pitch = o->vid[0].pitch;
    uint64_t size = o->vid[0].size;
    uint32_t handle[NBUF];
    for (int b = 0; b < NBUF; b++)
        handle[b] = o->vid[b].handle;
    pthread_mutex_unlock(&o->lock);
    if (!fits) {
        wake();
        return false;
    }
    if (!idle)
        return false;

    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
    f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    f.fmt.pix_mp.width = d->cw;
    f.fmt.pix_mp.height = d->ch;
    f.fmt.pix_mp.num_planes = 1;
    f.fmt.pix_mp.plane_fmt[0].bytesperline = pitch;
    if (xioctl(d->fd, VIDIOC_S_FMT, &f)) {
        LOG("video: output %d: decoder capture format: %s", o->n, strerror(errno));
        return false;
    }
    if (f.fmt.pix_mp.plane_fmt[0].bytesperline != pitch || f.fmt.pix_mp.plane_fmt[0].sizeimage > size ||
        f.fmt.pix_mp.height != (uint32_t)nv12_rows(d->vh)) {
        LOG("video: output %d: decoder wants %ux%u, %u bytes per line, %u bytes; display buffers have %u, %llu",
            o->n, f.fmt.pix_mp.width, f.fmt.pix_mp.height, f.fmt.pix_mp.plane_fmt[0].bytesperline,
            f.fmt.pix_mp.plane_fmt[0].sizeimage, pitch, (unsigned long long)size);
        return false;
    }
    struct v4l2_requestbuffers rb = { .count = NBUF, .type = f.type, .memory = V4L2_MEMORY_DMABUF };
    if (xioctl(d->fd, VIDIOC_REQBUFS, &rb) || rb.count < NBUF) {
        LOG("video: output %d: decoder buffers: %s", o->n, strerror(errno));
        return false;
    }
    for (int b = 0; b < NBUF; b++)
        if (drmPrimeHandleToFD(drm_fd, handle[b], DRM_CLOEXEC | DRM_RDWR, &d->dmabuf[b])) {
            LOG("video: output %d: cannot export display buffer: %s", o->n, strerror(errno));
            d->cap_on = true; /* so that stop cleans up */
            hwdec_cap_stop(o, d);
            return false;
        }
    int type = f.type;
    if (xioctl(d->fd, VIDIOC_STREAMON, &type)) {
        LOG("video: output %d: decoder start: %s", o->n, strerror(errno));
        d->cap_on = true;
        hwdec_cap_stop(o, d);
        return false;
    }
    d->cap_on = true;
    d->want_cap = false;
    LOG("video: output %d: decoding %dx%d into the display buffers", o->n, d->vw, d->vh);
    return true;
}

/* Queue every free display buffer to the decoder. */
void hwdec_refill(struct output *o, struct hwdec *d)
{
    if (!d->cap_on)
        return;
    for (int b = 0; b < NBUF; b++) {
        pthread_mutex_lock(&o->lock);
        pthread_mutex_lock(&share_mu);
        bool take = o->vstate[b] == B_FREE && b != o->last_video && !o->vuse[b];
        pthread_mutex_unlock(&share_mu);
        if (take)
            o->vstate[b] = B_WRITING;
        pthread_mutex_unlock(&o->lock);
        if (!take)
            continue;
        struct v4l2_plane pl = { .m.fd = d->dmabuf[b], .length = (uint32_t)o->vid[b].size };
        struct v4l2_buffer vb = { .index = b, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
                                  .memory = V4L2_MEMORY_DMABUF, .m.planes = &pl, .length = 1 };
        if (xioctl(d->fd, VIDIOC_QBUF, &vb)) {
            pthread_mutex_lock(&o->lock);
            o->vstate[b] = B_FREE;
            pthread_mutex_unlock(&o->lock);
        }
    }
}
