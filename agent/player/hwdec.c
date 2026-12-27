/* The hardware H.264 decoder (V4L2): finding, opening, closing. */
#include "hwdec.h"
#include "buffer.h"
#include "output.h"

#include <linux/videodev2.h>

#define HW_IN_SIZE (2 << 20)

char hw_dev[32]; /* the decoder's /dev/videoN, "" if there is none (set before the receivers start) */

/* The hardware decoder's device node into dev ("" if there is none). */
void hwdec_scan(char *dev, size_t n)
{
    *dev = 0;
    for (int i = 0; i < 64 && !*dev; i++) {
        char path[64], name[64] = "";
        snprintf(path, sizeof path, "/sys/class/video4linux/video%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(name, sizeof name, f) && !strncmp(name, "bcm2835-codec-decode", 20))
            snprintf(dev, n, "/dev/video%d", i);
        fclose(f);
    }
}

void hwdec_find(void)
{
    hwdec_scan(hw_dev, sizeof hw_dev);
    LOG("video: hardware H.264 decoder %s", *hw_dev ? hw_dev : "not available");
}

int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do
        r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR);
    return r;
}

/* Give the capture buffers back to the output (stream off returns them all). */
void hwdec_cap_stop(struct output *o, struct hwdec *d)
{
    if (!d->cap_on)
        return;
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    xioctl(d->fd, VIDIOC_STREAMOFF, &type);
    struct v4l2_requestbuffers rb = { .count = 0, .type = type, .memory = V4L2_MEMORY_DMABUF };
    xioctl(d->fd, VIDIOC_REQBUFS, &rb);
    pthread_mutex_lock(&o->lock);
    for (int b = 0; b < NBUF; b++)
        if (o->vstate[b] == B_WRITING)
            o->vstate[b] = B_FREE;
    pthread_mutex_unlock(&o->lock);
    for (int b = 0; b < NBUF; b++) {
        if (d->dmabuf[b] >= 0)
            close(d->dmabuf[b]);
        d->dmabuf[b] = -1;
    }
    d->cap_on = false;
}

void hwdec_close(struct output *o, struct hwdec *d)
{
    if (d->fd < 0)
        return;
    hwdec_cap_stop(o, d);
    int type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    xioctl(d->fd, VIDIOC_STREAMOFF, &type);
    for (int i = 0; i < HW_IN_BUFS; i++)
        if (d->in[i].map)
            munmap(d->in[i].map, d->in[i].len);
    close(d->fd);
    LOG("video: output %d: hardware decoder closed (%llu of %llu frames decoded)", o->n,
        (unsigned long long)d->decoded, (unsigned long long)d->fed);
    memset(d, 0, sizeof *d);
    d->fd = -1;
}

/* dev: the decoder (hw_dev). w x h: the stream's size (NDI, or the SPS). */
bool hwdec_open(struct output *o, struct hwdec *d, const char *dev, int w, int h)
{
    memset(d, 0, sizeof *d);
    for (int b = 0; b < NBUF; b++)
        d->dmabuf[b] = -1;
    d->need_key = true;
    d->fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (d->fd < 0) {
        LOG("video: output %d: cannot open %s: %s", o->n, dev, strerror(errno));
        return false;
    }
    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
    f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    f.fmt.pix_mp.width = w;
    f.fmt.pix_mp.height = h;
    f.fmt.pix_mp.num_planes = 1;
    f.fmt.pix_mp.plane_fmt[0].sizeimage = HW_IN_SIZE;
    struct v4l2_requestbuffers rb = { .count = HW_IN_BUFS, .type = f.type, .memory = V4L2_MEMORY_MMAP };
    struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
    if (xioctl(d->fd, VIDIOC_S_FMT, &f) || xioctl(d->fd, VIDIOC_REQBUFS, &rb) || rb.count < 1 ||
        xioctl(d->fd, VIDIOC_SUBSCRIBE_EVENT, &sub))
        goto fail;
    for (uint32_t i = 0; i < rb.count && i < HW_IN_BUFS; i++) {
        struct v4l2_plane pl = { 0 };
        struct v4l2_buffer b = { .index = i, .type = f.type, .memory = V4L2_MEMORY_MMAP, .m.planes = &pl,
                                 .length = 1 };
        if (xioctl(d->fd, VIDIOC_QUERYBUF, &b))
            goto fail;
        d->in[i].len = pl.length;
        d->in[i].map = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, d->fd, pl.m.mem_offset);
        if (d->in[i].map == MAP_FAILED) {
            d->in[i].map = NULL;
            goto fail;
        }
    }
    int type = f.type;
    if (xioctl(d->fd, VIDIOC_STREAMON, &type))
        goto fail;
    /* The size is known: set the capture side up now. The decoder reports a format change
     * (source change event) only if the stream turns out different. */
    d->vw = d->cw = w;
    d->vh = h;
    d->ch = nv12_rows(h);
    d->want_cap = true;
    LOG("video: output %d: hardware H.264 decoding (%s)", o->n, dev);
    return true;
fail:
    LOG("video: output %d: hardware decoder setup failed: %s", o->n, strerror(errno));
    hwdec_close(o, d);
    return false;
}
