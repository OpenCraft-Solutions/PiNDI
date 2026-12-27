/* USB camera controls: anti-flicker and shutter. */
#include "camera_ctrl.h"
#include "device.h"
#include "input.h"
#include "local_feed.h"

#include <linux/videodev2.h>

/* ------------------------------------------------------------------ USB camera flicker settings */

/* LED lights flicker at twice the mains frequency (120 Hz in North America; cheap ones at 60 Hz). A
 * camera takes no flicker into the picture when its shutter is open for whole flicker cycles: 1/60 s
 * or 1/120 s on 60 Hz power (1/50, 1/100 on 50 Hz). USB cameras (webcams, PTZ cameras) are set here,
 * at every start: they forget it when unplugged. Capture cards have no such settings: the camera
 * behind them is set on the camera itself. Nothing is touched while the settings are empty, so what
 * was set on a PTZ camera's own menu stays. */
static bool ctrl_query(int fd, uint32_t id, struct v4l2_queryctrl *q)
{
    memset(q, 0, sizeof *q);
    q->id = id;
    return !xioctl(fd, VIDIOC_QUERYCTRL, q) && !(q->flags & V4L2_CTRL_FLAG_DISABLED);
}

static bool ctrl_offers(int fd, const struct v4l2_queryctrl *q, int v)
{
    if (v < q->minimum || v > q->maximum)
        return false;
    struct v4l2_querymenu qm = { .id = q->id, .index = (uint32_t)v };
    return q->type != V4L2_CTRL_TYPE_MENU || !xioctl(fd, VIDIOC_QUERYMENU, &qm);
}

static bool ctrl_set(int fd, uint32_t id, int v)
{
    struct v4l2_control c = { .id = id, .value = v };
    return !xioctl(fd, VIDIOC_S_CTRL, &c);
}

void camera_flicker(struct input *in, int fd)
{
    static const char *const freq[] = { "off", "50 Hz", "60 Hz", "automatic" };
    char a[78] = "", b[78] = ""; /* both fit in camctl */
    struct v4l2_queryctrl q = { 0 }, e = { 0 };
    if (in->antiflicker >= 0) {
        const char *f = freq[in->antiflicker];
        if (!ctrl_query(fd, V4L2_CID_POWER_LINE_FREQUENCY, &q))
            snprintf(a, sizeof a, "anti-flicker: not a setting of this device");
        else if (!ctrl_offers(fd, &q, in->antiflicker))
            snprintf(a, sizeof a, "anti-flicker %s: not offered by this device", f);
        else if (!ctrl_set(fd, q.id, in->antiflicker))
            snprintf(a, sizeof a, "anti-flicker %s: refused (%s)", f, strerror(errno));
        else
            snprintf(a, sizeof a, "anti-flicker %s", f);
    }
    if (in->shutter == 0) {
        /* Automatic: the camera's default mode, unless that is manual (aperture priority is UVC's auto). */
        int mode = -1;
        if (ctrl_query(fd, V4L2_CID_EXPOSURE_AUTO, &q))
            mode = q.default_value != V4L2_EXPOSURE_MANUAL ? q.default_value
                 : ctrl_offers(fd, &q, V4L2_EXPOSURE_APERTURE_PRIORITY) ? V4L2_EXPOSURE_APERTURE_PRIORITY
                 : ctrl_offers(fd, &q, V4L2_EXPOSURE_AUTO) ? V4L2_EXPOSURE_AUTO : -1;
        if (mode < 0)
            snprintf(b, sizeof b, "shutter: not a setting of this device");
        else
            snprintf(b, sizeof b, "shutter automatic%s", ctrl_set(fd, q.id, mode) ? "" : " (refused)");
    } else if (in->shutter > 0) {
        int mode = !ctrl_query(fd, V4L2_CID_EXPOSURE_AUTO, &q) ? -1
                 : ctrl_offers(fd, &q, V4L2_EXPOSURE_MANUAL) ? V4L2_EXPOSURE_MANUAL
                 : ctrl_offers(fd, &q, V4L2_EXPOSURE_SHUTTER_PRIORITY) ? V4L2_EXPOSURE_SHUTTER_PRIORITY : -1;
        if (mode < 0 || !ctrl_query(fd, V4L2_CID_EXPOSURE_ABSOLUTE, &e)) {
            snprintf(b, sizeof b, "shutter 1/%d s: this device has no manual shutter", in->shutter);
        } else {
            ctrl_set(fd, q.id, mode); /* first: the exposure time is ignored while it's automatic */
            int want = (10000 + in->shutter / 2) / in->shutter; /* in 100 us */
            int v = want < e.minimum ? e.minimum : want > e.maximum ? e.maximum : want;
            struct v4l2_control c = { .id = e.id };
            if (!ctrl_set(fd, e.id, v) || xioctl(fd, VIDIOC_G_CTRL, &c))
                snprintf(b, sizeof b, "shutter 1/%d s: refused (%s)", in->shutter, strerror(errno));
            else if (c.value == want)
                snprintf(b, sizeof b, "shutter 1/%d s", in->shutter);
            else
                snprintf(b, sizeof b, "shutter %.1f ms (1/%d s is outside this camera's range)", c.value / 10.0,
                         in->shutter);
        }
    }
    char msg[sizeof in->camctl];
    snprintf(msg, sizeof msg, "%s%s%s", a, *a && *b ? ", " : "", b);
    if (strcmp(msg, in->camctl) && *msg)
        LOG("input %d: %s", in->n, msg);
    snprintf(in->camctl, sizeof in->camctl, "%s", msg);
}
