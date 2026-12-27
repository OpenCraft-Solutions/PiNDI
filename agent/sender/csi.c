/* CSI-2 HDMI bridges (TC358743): EDID, setup, sound, signal changes. */
#include "csi.h"
#include "capture_mode.h"
#include "csi_graph.h"
#include "device.h"

#include <linux/media.h>
#include <linux/videodev2.h>

/* ------------------------------------------------------------------ CSI-2 HDMI bridges (TC358743) */

/* An HDMI-to-CSI-2 bridge on a camera connector has no capture modes to choose from: it delivers
 * whatever the HDMI source sends (raw UYVY here). So it is set up from the source: an EDID that
 * offers only modes its CSI-2 lanes can carry, the source's timings, then the same format on every
 * link from the bridge to the receiver's video node (rp1-cfe on the Pi 5, unicam on the Pi 3/4).
 * Without a media controller (unicam's default) the video node itself takes the bridge's ioctls. */

/* PiNDI's EDIDs (display "PiNDI", checked with edid-decode), with stereo LPCM audio at 48 kHz only: over
 * I2S the bridge's clock sets the rate, and the audio is captured as 48 kHz (44.1 would play too fast). 4 lanes:
 * 1080p60 (preferred), 1080p50/30/25/24, 720p60/50, SD. 2 lanes: 1080p30 (preferred), 1080p25/24,
 * 720p60/50, SD - nothing over 74.25 MHz, which needs a third lane. */
static const uint8_t edid_4lane[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x41, 0xc4, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x24, 0x01, 0x03, 0x80, 0x30, 0x1b, 0x78, 0x0e, 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26,
    0x0f, 0x50, 0x54, 0x21, 0x08, 0x00, 0x81, 0xc0, 0xd1, 0xc0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
    0x45, 0x00, 0xe0, 0x0e, 0x11, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x18, 0x3d, 0x0f,
    0x44, 0x0f, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x50,
    0x69, 0x4e, 0x44, 0x49, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0x10,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x73,
    0x02, 0x03, 0x20, 0xc1, 0x4a, 0x10, 0x1f, 0x22, 0x21, 0x20, 0x04, 0x13, 0x01, 0x02, 0x11, 0x23,
    0x09, 0x04, 0x07, 0x83, 0x01, 0x00, 0x00, 0x65, 0x03, 0x0c, 0x00, 0x10, 0x00, 0xe2, 0x00, 0x4a,
    [255] = 0xa8,
};
static const uint8_t edid_2lane[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x41, 0xc4, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x24, 0x01, 0x03, 0x80, 0x30, 0x1b, 0x78, 0x0e, 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26,
    0x0f, 0x50, 0x54, 0x21, 0x08, 0x00, 0x81, 0xc0, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x1d, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
    0x45, 0x00, 0xe0, 0x0e, 0x11, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x18, 0x3d, 0x0f,
    0x44, 0x08, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x50,
    0x69, 0x4e, 0x44, 0x49, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0x10,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x26,
    0x02, 0x03, 0x1e, 0xc1, 0x48, 0x22, 0x21, 0x20, 0x04, 0x13, 0x01, 0x02, 0x11, 0x23, 0x09, 0x04,
    0x07, 0x83, 0x01, 0x00, 0x00, 0x65, 0x03, 0x0c, 0x00, 0x10, 0x00, 0xe2, 0x00, 0x4a,
    [255] = 0xdb,
};

/* The EDID for the lanes, unless the bridge has it already (a new one makes the source look again). */
static void csi_edid(int n, const struct csi *c)
{
    const uint8_t *want = c->lanes >= 3 ? edid_4lane : edid_2lane;
    uint8_t have[256];
    struct v4l2_edid e = { .blocks = 2, .edid = have };
    if (!xioctl(c->sd, VIDIOC_G_EDID, &e) && e.blocks == 2 && !memcmp(have, want, sizeof have))
        return;
    memcpy(have, want, sizeof have); /* S_EDID writes the array back: it can't be the read-only one */
    struct v4l2_edid s = { .blocks = 2, .edid = have };
    if (xioctl(c->sd, VIDIOC_S_EDID, &s))
        LOG("input %d: cannot give the HDMI bridge its EDID: %s", n, strerror(errno));
    else
        LOG("input %d: HDMI bridge: %d CSI-2 lanes, the source is offered up to %s", n, c->lanes,
            c->lanes >= 3 ? "1080p60" : "1080p30");
}

/* Set up the bridge behind the receiver's video node fd from the HDMI source, and the video node
 * for its picture (UYVY) in m. NULL when it is ready, else why there is no picture (c->why). */
const char *csi_setup(int n, int fd, const char *bus, struct csi *c, struct mode *m)
{
    struct csi_graph *g = calloc(1, sizeof *g);
    int mfd = g ? csi_graph_load(bus, g) : -1;
    const struct media_entity_desc *bridge = NULL, *video = NULL;
    struct stat st;
    bool have_st = !fstat(fd, &st);
    for (int i = 0; mfd >= 0 && i < g->nent; i++) {
        if (!strncmp(g->ent[i].name, "tc358743", 8))
            bridge = &g->ent[i];
        if (have_st && g->ent[i].dev.major == major(st.st_rdev) && g->ent[i].dev.minor == minor(st.st_rdev))
            video = &g->ent[i];
    }
    const char *why = NULL;
    c->lanes = 2;
    c->link_hz = 486000000; /* the overlays' default: 972 Mbit/s a lane */
    if (!bridge) {
        why = "no HDMI bridge on this camera connector (is it set up under Camera connectors?)";
        goto done;
    }
    char dir[PATH_MAX];
    if (bridge->dev.major) { /* media controller: the bridge has its own node */
        c->sd = open_devnum(bridge->dev.major, bridge->dev.minor);
        c->own_sd = c->sd >= 0;
        snprintf(dir, sizeof dir, "/sys/dev/char/%u:%u/device/of_node", bridge->dev.major, bridge->dev.minor);
    } else { /* the receiver passes everything on to it */
        c->sd = fd;
        snprintf(dir, sizeof dir, "/sys/bus/i2c/drivers/tc358743/%s/of_node", strchr(bridge->name, ' ') ?
                 strchr(bridge->name, ' ') + 1 : "");
    }
    if (c->sd < 0) {
        why = "cannot open the HDMI bridge";
        goto done;
    }
    csi_dt(c, dir);
    struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
    xioctl(c->sd, VIDIOC_SUBSCRIBE_EVENT, &sub); /* before the timings are read: no change is missed */
    csi_edid(n, c);

    struct v4l2_dv_timings t = { 0 };
    if (xioctl(c->sd, VIDIOC_QUERY_DV_TIMINGS, &t)) {
        why = errno == ENOLINK ? "no HDMI signal" : errno == ENOLCK ? "HDMI signal not stable yet" :
              errno == ERANGE ? "the HDMI source's mode is not supported" : "cannot read the HDMI signal";
        goto done;
    }
    const struct v4l2_bt_timings *bt = &t.bt;
    uint64_t htot = V4L2_DV_BT_FRAME_WIDTH(bt), vtot = V4L2_DV_BT_FRAME_HEIGHT(bt);
    double fps = htot && vtot ? (double)bt->pixelclock / ((double)htot * vtot) : 0;
    if (bt->interlaced) {
        snprintf(c->why, sizeof c->why, "the HDMI source sends %ux%ui, interlaced: set it to a progressive mode",
                 bt->width, bt->height);
        why = c->why;
        goto done;
    }
    /* As the TC358743 driver counts: active pixels, 16 bits each (UYVY), per lane twice the link frequency. */
    uint64_t lane_bps = c->link_hz * 2;
    int need = (int)(((uint64_t)((double)bt->width * bt->height * fps * 16) + lane_bps - 1) / lane_bps);
    if (need > c->lanes) {
        snprintf(c->why, sizeof c->why, "%ux%up%.4g from the HDMI source needs %d CSI-2 lanes, this connector has "
                 "%d: set the source to 1080p30 or lower", bt->width, bt->height, fps, need, c->lanes);
        why = c->why;
        goto done;
    }
    if (xioctl(c->sd, VIDIOC_S_DV_TIMINGS, &t)) {
        why = "the HDMI bridge refused the source's timings";
        goto done;
    }
    int w = (int)bt->width, h = (int)bt->height;
    if (c->own_sd) {
        if (subdev_fmt(c->sd, 0, w, h)) {
            why = "the HDMI bridge cannot send UYVY";
            goto done;
        }
        if (video && (why = csi_route(mfd, g, video->id, bridge->id, w, h)))
            goto done;
    }
    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    f.fmt.pix.width = (uint32_t)w;
    f.fmt.pix.height = (uint32_t)h;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_UYVY;
    f.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(fd, VIDIOC_S_FMT, &f) || f.fmt.pix.pixelformat != V4L2_PIX_FMT_UYVY || (int)f.fmt.pix.width != w ||
        (int)f.fmt.pix.height != h) {
        why = "the camera connector cannot capture the HDMI picture";
        goto done;
    }
    /* 59.94 and the like as 1001ths, the rest in thousandths. */
    double k = fps * 1.001;
    bool ntsc = fabs(k - lround(k)) < 0.005 && fabs(fps - lround(fps)) > 0.01;
    *m = (struct mode){ .fourcc = V4L2_PIX_FMT_UYVY, .w = w, .h = h, .fps = fps, .num = ntsc ? 1001 : 1000,
                        .den = (uint32_t)(ntsc ? lround(k) * 1000 : lround(fps * 1000)),
                        .bpl = (int)f.fmt.pix.bytesperline };
done:
    if (mfd >= 0)
        close(mfd);
    free(g);
    return why;
}

#ifndef V4L2_CID_USER_TC358743_BASE
#define V4L2_CID_USER_TC358743_BASE (V4L2_CID_USER_BASE + 0x1080)
#endif
#define TC358743_CID_AUDIO_SAMPLING_RATE (V4L2_CID_USER_TC358743_BASE + 0) /* the driver's (include/media/i2c) */

/* The sample rate of the HDMI source's sound, in Hz (0: none, or unknown). */
int csi_audio_rate(const struct csi *c)
{
    struct v4l2_control ctl = { .id = TC358743_CID_AUDIO_SAMPLING_RATE };
    return c->sd >= 0 && !xioctl(c->sd, VIDIOC_G_CTRL, &ctl) ? ctl.value : 0;
}

/* A source change (other mode, unplugged) was signalled: the bridge must be set up again. */
bool csi_changed(struct csi *c)
{
    bool changed = false;
    struct v4l2_event ev;
    while (!xioctl(c->sd, VIDIOC_DQEVENT, &ev))
        changed |= ev.type == V4L2_EVENT_SOURCE_CHANGE;
    return changed;
}

void csi_close(struct csi *c, int fd)
{
    if (c->sd >= 0 && c->sd != fd) {
        struct v4l2_event_subscription sub = { .type = V4L2_EVENT_ALL };
        xioctl(c->sd, VIDIOC_UNSUBSCRIBE_EVENT, &sub);
        if (c->own_sd)
            close(c->sd);
    }
    c->sd = -1;
}
