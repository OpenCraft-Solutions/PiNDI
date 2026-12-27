/* Capturing from a device: the capture loop. Its steps are in cap_*.c, its state in cap.h. */
#include "capture.h"
#include "cap.h"
#include "device.h"
#include "hwenc.h"
#include "input.h"
#include "local_feed.h"
#include "ndi_send.h"
#include "status.h"
#include "worker.h"

#include <turbojpeg.h>

/* Everything run_device started, stopped and freed: the workers and the NDI thread first. */
static void cap_close(struct cap *s)
{
    struct pipeline *pl = &s->pl;
    if (s->started)
        pipeline_drain(pl, s->seq);
    if (s->ndi_started)
        ndi_wait_idle(pl); /* NDI is done with our buffers after this */
    pthread_mutex_lock(&pl->mu);
    pl->quit = true;
    pthread_cond_broadcast(&pl->cv);
    pthread_mutex_unlock(&pl->mu);
    for (int i = 0; i < s->started; i++)
        pthread_join(pl->w[i].thr, NULL);
    if (s->ndi_started)
        pthread_join(pl->ndi_thr, NULL);
    if (pl->hx)
        memset(pl->out, 0, sizeof pl->out); /* the encoder's buffers */
    hwenc_close(&pl->enc);
    hwenc_close(&pl->alt);
    for (int i = 0; i < MAX_WORKERS; i++) {
        if (pl->w[i].tj)
            tjDestroy(pl->w[i].tj);
        free(pl->w[i].src);
        free(pl->w[i].planes);
    }
    for (int i = 0; i < NOUT; i++)
        free(pl->out[i]);
    free(pl->df);
    if (s->streaming)
        xioctl(s->fd, VIDIOC_STREAMOFF, &s->type);
    for (int i = 0; i < s->nbuf; i++)
        if (s->buf[i].start)
            munmap(s->buf[i].start, s->buf[i].len);
    csi_close(&s->csi, s->fd);
    close(s->fd);
    if (running && s->streaming) /* else the reason it didn't start stays in the status */
        status(s->in, "device lost, retrying", s->mode_desc, 0, 0, 0);
}

/* Until the device goes, its signal stops for 5 s or an HDMI source changes mode. */
static void cap_loop(struct cap *s)
{
    struct input *in = s->in;
    s->t0 = s->t_log = now_ms();
    while (running) {
        if (in->lf)
            STORE(in->lf->writer_ms, now_ms());
        int r = cap_wait(s);
        if (r < 0)
            break;
        if (!r)
            continue;
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (xioctl(s->fd, VIDIOC_DQBUF, &b)) {
            if (errno == EAGAIN)
                continue;
            break;
        }
        cap_frame(s, &b);
        uint64_t now = now_ms();
        if (now - s->t0 >= 2000 || (now - s->t0 >= 500 && LOAD(in->tally) != s->tally)) /* on air: said soon */
            cap_status(s, now);
        if (now - s->t_log >= 60000)
            cap_log(s, now);
    }
}

void run_device(struct input *in, NDIlib_send_instance_t send)
{
    struct cap s = { .in = in, .send = send, .fd = open(in->device, O_RDWR | O_NONBLOCK | O_CLOEXEC),
                     .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .seq = 1, .csi = { .sd = -1 } };
    if (s.fd < 0) {
        status(in, "waiting for device", NULL, 0, 0, 0);
        return;
    }
    s.pl = (struct pipeline){ .in = in, .send = send, .next = 1, .df_next = 1, .pending = -1, .enc = { .fd = -1 },
                              .alt = { .fd = -1 } };
    pthread_mutex_init(&s.pl.mu, NULL);
    pthread_cond_init(&s.pl.cv, NULL);
    if (cap_mode(&s) && cap_buffers(&s) && cap_pipeline(&s))
        cap_loop(&s);
    cap_close(&s);
}
