/* Opening a capture device: its mode (an HDMI bridge's, or the best the device offers) and its buffers. */
#include "cap.h"
#include "camera_ctrl.h"
#include "csi_graph.h"
#include "device.h"
#include "input.h"
#include "local_feed.h"
#include "status.h"
#include "thumb.h"

/* An HDMI-to-CSI-2 bridge: the mode of what is plugged in. */
static bool cap_mode_csi(struct cap *s, const char *bus)
{
    struct input *in = s->in;
    const char *why = csi_setup(in->n, s->fd, bus, &s->csi, &s->m);
    if (strcmp(why ? why : "", in->csi_why)) { /* each change once, not every retry */
        if (why)
            LOG("input %d: %s", in->n, why);
        snprintf(in->csi_why, sizeof in->csi_why, "%s", why ? why : "");
    }
    if (why) {
        status(in, why, NULL, 0, 0, 0);
        thumb_unlink(in->n);
        return false;
    }
    snprintf(s->mode_desc, sizeof s->mode_desc, "HDMI %dx%dp%.4g", s->m.w, s->m.h, (double)s->m.den / s->m.num);
    return true;
}

/* A USB camera or capture stick: the mode asked for, or the best it offers. */
static bool cap_mode_v4l2(struct cap *s)
{
    struct input *in = s->in;
    struct mode *m = &s->m;
    if (!choose_mode(s->fd, in->mode_s, m)) {
        status(in, "no usable video format", NULL, 0, 0, 0);
        return false;
    }
    struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    fmt.fmt.pix.width = m->w;
    fmt.fmt.pix.height = m->h;
    fmt.fmt.pix.pixelformat = m->fourcc;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(s->fd, VIDIOC_S_FMT, &fmt)) {
        status(in, "cannot set format", NULL, 0, 0, 0);
        return false;
    }
    m->w = fmt.fmt.pix.width;
    m->h = fmt.fmt.pix.height;
    m->bpl = fmt.fmt.pix.bytesperline;
    struct v4l2_streamparm parm = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    parm.parm.capture.timeperframe.numerator = m->num;
    parm.parm.capture.timeperframe.denominator = m->den;
    if (!xioctl(s->fd, VIDIOC_S_PARM, &parm) && parm.parm.capture.timeperframe.numerator) {
        m->num = parm.parm.capture.timeperframe.numerator;
        m->den = parm.parm.capture.timeperframe.denominator;
    }
    snprintf(s->mode_desc, sizeof s->mode_desc, "%.4s %dx%d@%.4g", (const char *)&m->fourcc, m->w, m->h,
             (double)m->den / m->num);
    camera_flicker(in, s->fd);
    return true;
}

/* The mode, and the input's size and rate from it. False: none (the status says why). */
bool cap_mode(struct cap *s)
{
    struct input *in = s->in;
    char bus[64];
    if (csi_receiver(s->fd, bus, sizeof bus) ? !cap_mode_csi(s, bus) : !cap_mode_v4l2(s))
        return false;
    struct mode *m = &s->m;
    if (m->bpl < m->w * 2)
        m->bpl = m->w * 2;
    if (in->w != m->w || in->h != m->h) {
        free(in->black); /* the black frame is made at the new size when needed */
        in->black = NULL;
    }
    in->w = m->w;
    in->h = m->h;
    in->fps_n = (int)m->den;
    in->fps_d = (int)m->num;
    if (!local_setup(in, m->w, m->h, LOCAL_422P, (int)m->den, (int)m->num))
        LOG("input %d: no shared memory for this device's own display: %s", in->n, strerror(errno));
    return true;
}

/* The device's buffers, mapped and queued, and capture started. */
bool cap_buffers(struct cap *s)
{
    struct v4l2_requestbuffers req = { .count = NCAP, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (xioctl(s->fd, VIDIOC_REQBUFS, &req) || req.count < 2) {
        status(s->in, "cannot allocate capture buffers", s->mode_desc, 0, 0, 0);
        return false;
    }
    for (s->nbuf = 0; s->nbuf < (int)req.count && s->nbuf < NCAP; s->nbuf++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = s->nbuf };
        if (xioctl(s->fd, VIDIOC_QUERYBUF, &b))
            break;
        struct capbuf *c = &s->buf[s->nbuf];
        c->len = b.length;
        c->start = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, b.m.offset);
        if (c->start == MAP_FAILED) {
            c->start = NULL;
            break;
        }
        xioctl(s->fd, VIDIOC_QBUF, &b);
    }
    if (s->nbuf < 2 || xioctl(s->fd, VIDIOC_STREAMON, &s->type)) {
        status(s->in, "cannot start capture", s->mode_desc, 0, 0, 0);
        return false;
    }
    s->streaming = true;
    return true;
}
