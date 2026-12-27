/* The capture loop's frames: waiting for one (black while there is no signal), and handing it to a worker. */
#include "cap.h"
#include "device.h"
#include "input.h"
#include "local_feed.h"
#include "ndi_send.h"
#include "srt_peer.h"
#include "status.h"
#include "thumb.h"
#include "worker.h"

/* No picture: black on this device's display too (planar 4:2:2), published as frame seq. */
static void local_black(struct input *in, struct pipeline *pl, uint64_t seq)
{
    struct local_feed *lf = in->lf;
    int slot = (int)(seq % LOCAL_SLOTS);
    size_t ysz = (size_t)in->w * in->h;
    uint8_t *base = in->lf_frames + (size_t)slot * lf->slot_size;
    STORE(lf->slot_seq[slot], 0);
    memset(base, 16, ysz);
    memset(base + ysz, 128, ysz);
    lf->fmt = LOCAL_422P;
    lf->slot_time[slot] = capture_time(&(struct timeval){ 0 });
    STORE(lf->slot_seq[slot], seq);
    STORE(lf->seq, seq);
    pthread_mutex_lock(&pl->mu);
    pl->next = seq + 1;
    pl->df_next = seq + 1;
    pthread_mutex_unlock(&pl->mu);
}

/* A second without a frame: black to the receivers and this device's display. */
static void cap_no_signal(struct cap *s)
{
    struct input *in = s->in;
    status(in, "no signal", s->mode_desc, 0, 0, 0);
    thumb_unlink(in->n);
    pipeline_drain(&s->pl, s->seq);
    ndi_wait_idle(&s->pl); /* send_black sends directly */
    send_black(in, s->send);
    if (local_wanted(in->lf) && in->lf_frames)
        local_black(in, &s->pl, s->seq++);
}

/* Wait (up to a second) for a frame. 1: one is ready; 0: not yet, wait again; -1: stop (the device is set up
 * again). */
int cap_wait(struct cap *s)
{
    struct csi *csi = &s->csi;
    /* A CSI-2 bridge also signals source changes (POLLPRI), on its own node or on the video node. */
    struct pollfd p[2] = { { .fd = s->fd, .events = POLLIN | (csi->sd == s->fd ? POLLPRI : 0) },
                           { .fd = csi->sd, .events = POLLPRI } };
    int np = csi->sd >= 0 && csi->sd != s->fd ? 2 : 1;
    int r = poll(p, np, 1000);
    if (r > 0 && csi->sd >= 0 && (p[np - 1].revents & POLLPRI) && csi_changed(csi)) {
        LOG("input %d: the HDMI source changed", s->in->n);
        return -1; /* set up again for the new mode */
    }
    if (r == 0) {
        cap_no_signal(s);
        return ++s->timeouts >= 5 ? -1 : 0; /* after 5 s: re-open the device */
    }
    if (r < 0 || (p[0].revents & (POLLERR | POLLHUP)))
        return -1;
    return (p[0].revents & POLLIN) ? 1 : 0;
}

/* Frame b to the next worker (it waits for that one to be free); the buffer goes back to the device. */
static void cap_hand_out(struct cap *s, struct v4l2_buffer *b, bool sending)
{
    struct pipeline *pl = &s->pl;
    struct worker *wk = &pl->w[s->seq % pl->nw];
    pthread_mutex_lock(&pl->mu);
    while (wk->busy)
        pthread_cond_wait(&pl->cv, &pl->mu);
    pthread_mutex_unlock(&pl->mu);
    if (wk->cap < b->bytesused) {
        free(wk->src);
        wk->cap = b->bytesused;
        wk->src = malloc(wk->cap);
        if (!wk->src)
            wk->cap = 0;
    }
    wk->len = wk->src ? b->bytesused : 0;
    if (wk->len)
        memcpy(wk->src, s->buf[b->index].start, wk->len);
    xioctl(s->fd, VIDIOC_QBUF, b);
    wk->time = capture_time(&b->timestamp);
    wk->ndi = sending;
    wk->local = s->local;
    pthread_mutex_lock(&pl->mu);
    wk->seq = s->seq++;
    wk->busy = true;
    pthread_cond_broadcast(&pl->cv);
    pthread_mutex_unlock(&pl->mu);
}

/* A captured frame: decoded and sent while someone receives it or this device shows it, else skipped. */
void cap_frame(struct cap *s, struct v4l2_buffer *b)
{
    struct input *in = s->in;
    s->timeouts = 0;
    s->cam++;
    STORE(in->frame_ms, now_ms());
    /* The SDK encodes (full and preview stream) even with nobody connected: with no receivers,
     * skip decoding and sending altogether. That's most of the CPU (and heat) on a Pi 3. */
    uint64_t tnow = now_ms();
    if (s->send && tnow - s->conns_checked >= 250) {
        s->conns = ndi->send_get_no_connections(s->send, 0);
        s->conns_checked = tnow;
        pthread_mutex_lock(&s->pl.mu);
        s->pl.ndi_conns = s->conns;
        pthread_mutex_unlock(&s->pl.mu);
    }
    s->local = local_wanted(in->lf);
    /* RTP is sent whether or not anyone receives it; SRT knows its receivers (the offer's too). */
    s->offered = in->offer ? srt_peers(&in->s) : 0;
    bool sending = s->conns > 0 || s->pl.rtp || (s->pl.srt && srt_peers(&in->s)) || s->offered;
    if (!sending && !s->local) {
        if (thumb_due(in)) /* nothing decodes it: the preview straight from the device's buffer */
            thumb_frame(in, &s->m, s->buf[b->index].start, b->bytesused);
        xioctl(s->fd, VIDIOC_QBUF, b);
        s->idle = true;
        return;
    }
    if (s->idle)
        LOG("input %d: %s, sending", in->n, sending ? "receiver connected" : "shown on this device");
    s->idle = false;
    cap_hand_out(s, b, sending);
}
