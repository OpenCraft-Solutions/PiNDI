/* The hardware H.264 encoder (V4L2): finding, opening, closing. */
#include "hwenc.h"
#include "capture_mode.h"
#include "device.h"
#include "ndi_frames.h"

#include <linux/videodev2.h>

char enc_dev[32]; /* "" = no hardware H.264 encoder */
/* Advanced SDK only (NULL with the standard SDK, which cannot send compressed video). */
int (*ndi_target_bit_rate)(NDIlib_send_instance_t, const NDIlib_video_frame_v2_t *);
bool (*ndi_keyframe_required)(NDIlib_send_instance_t, const NDIlib_video_frame_v2_t *);

void hwenc_find(void)
{
    for (int i = 0; i < 64 && !*enc_dev; i++) {
        char path[64], name[64] = "";
        snprintf(path, sizeof path, "/sys/class/video4linux/video%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        if (fgets(name, sizeof name, f) && !strncmp(name, "bcm2835-codec-encode", 20) && !strstr(name, "image"))
            snprintf(enc_dev, sizeof enc_dev, "/dev/video%d", i);
        fclose(f);
    }
}

void hwenc_close(struct hwenc *e)
{
    if (e->fd < 0)
        return;
    int t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    xioctl(e->fd, VIDIOC_STREAMOFF, &t);
    t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    xioctl(e->fd, VIDIOC_STREAMOFF, &t);
    for (int i = 0; i < NOUT; i++)
        if (e->in_map[i])
            munmap(e->in_map[i], e->in_len[i]);
    for (int i = 0; i < ENC_OUT_BUFS; i++)
        if (e->out_map[i])
            munmap(e->out_map[i], e->out_len[i]);
    close(e->fd);
    free(e->pkt);
    memset(e, 0, sizeof *e);
    e->fd = -1;
}

void enc_ctrl(int fd, uint32_t id, int value)
{
    struct v4l2_control c = { .id = id, .value = value };
    xioctl(fd, VIDIOC_S_CTRL, &c);
}

/* send: the NDI sender (NDI|HX), NULL for RTP and SRT (what: their name). kbps: the bit rate asked for,
 * 0 = automatic. */
bool hwenc_open(struct hwenc *e, const struct mode *m, NDIlib_send_instance_t send, const char *what, int n,
                       int kbps)
{
    memset(e, 0, sizeof *e);
    e->fd = open(enc_dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (e->fd < 0)
        goto fail;
    struct v4l2_format in = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
    in.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_UYVY;
    in.fmt.pix_mp.width = m->w;
    in.fmt.pix_mp.height = m->h;
    in.fmt.pix_mp.num_planes = 1;
    struct v4l2_format out = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
    out.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    out.fmt.pix_mp.width = m->w;
    out.fmt.pix_mp.height = m->h;
    out.fmt.pix_mp.num_planes = 1;
    out.fmt.pix_mp.plane_fmt[0].sizeimage = 2 << 20;
    if (xioctl(e->fd, VIDIOC_S_FMT, &in) || xioctl(e->fd, VIDIOC_S_FMT, &out))
        goto fail;
    e->bpl = (int)in.fmt.pix_mp.plane_fmt[0].bytesperline;
    struct v4l2_streamparm sp = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE };
    sp.parm.output.timeperframe.numerator = m->num;
    sp.parm.output.timeperframe.denominator = m->den;
    xioctl(e->fd, VIDIOC_S_PARM, &sp);
    /* The bit rate NDI wants for HX at this size and rate; a keyframe every second; parameter sets
     * with every keyframe, so receivers can join any time. */
    NDIlib_video_frame_v2_t f = { .xres = m->w, .yres = m->h, .FourCC = (NDIlib_FourCC_video_type_e)NDI_LIB_FOURCC('H', '2', '6', '4'),
                                  .frame_rate_N = (int)m->den, .frame_rate_D = (int)m->num,
                                  .frame_format_type = NDIlib_frame_format_type_progressive };
    int bps = kbps > 0 ? kbps * 1000 : ndi_target_bit_rate && send ? ndi_target_bit_rate(send, &f) : 0;
    if (bps <= 0)
        bps = (int)((double)m->w * m->h * m->den / m->num * 0.1); /* ~12 Mbit/s at 1080p60 */
    if (bps > 25000000)
        bps = 25000000;
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE, bps);
    /* A keyframe at least every 30 frames: the encoder manages about 1080p30, so that's about a second
     * even from a 60 fps card (a period of 60 gave one every 2 s). */
    int period = (int)(m->den / m->num + 0.5);
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, period > 30 ? 30 : period);
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1);
    enc_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_LEVEL, V4L2_MPEG_VIDEO_H264_LEVEL_4_2);

    struct v4l2_requestbuffers rb = { .count = NOUT, .type = in.type, .memory = V4L2_MEMORY_MMAP };
    if (xioctl(e->fd, VIDIOC_REQBUFS, &rb) || rb.count < NOUT)
        goto fail;
    for (int i = 0; i < NOUT; i++) {
        struct v4l2_plane pl = { 0 };
        struct v4l2_buffer b = { .index = i, .type = in.type, .memory = V4L2_MEMORY_MMAP, .m.planes = &pl, .length = 1 };
        if (xioctl(e->fd, VIDIOC_QUERYBUF, &b))
            goto fail;
        e->in_len[i] = pl.length;
        e->in_map[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, e->fd, pl.m.mem_offset);
        if (e->in_map[i] == MAP_FAILED) {
            e->in_map[i] = NULL;
            goto fail;
        }
    }
    struct v4l2_requestbuffers ro = { .count = ENC_OUT_BUFS, .type = out.type, .memory = V4L2_MEMORY_MMAP };
    if (xioctl(e->fd, VIDIOC_REQBUFS, &ro) || ro.count < 1)
        goto fail;
    for (int i = 0; i < (int)ro.count && i < ENC_OUT_BUFS; i++) {
        struct v4l2_plane pl = { 0 };
        struct v4l2_buffer b = { .index = i, .type = out.type, .memory = V4L2_MEMORY_MMAP, .m.planes = &pl, .length = 1 };
        if (xioctl(e->fd, VIDIOC_QUERYBUF, &b))
            goto fail;
        e->out_len[i] = pl.length;
        e->out_map[i] = mmap(NULL, pl.length, PROT_READ, MAP_SHARED, e->fd, pl.m.mem_offset);
        if (e->out_map[i] == MAP_FAILED) {
            e->out_map[i] = NULL;
            goto fail;
        }
        if (xioctl(e->fd, VIDIOC_QBUF, &b))
            goto fail;
    }
    int t = in.type;
    if (xioctl(e->fd, VIDIOC_STREAMON, &t))
        goto fail;
    t = out.type;
    if (xioctl(e->fd, VIDIOC_STREAMON, &t))
        goto fail;
    e->frame_100ns = (int64_t)(10000000.0 * m->num / m->den);
    LOG("input %d: %s: hardware H.264 encoder %s, %.1f Mbit/s", n, what, enc_dev, bps / 1e6);
    return true;
fail:
    LOG("input %d: hardware H.264 encoder: %s - %s", n, strerror(errno), send ? "sending Full NDI" : "not sent");
    hwenc_close(e);
    return false;
}
