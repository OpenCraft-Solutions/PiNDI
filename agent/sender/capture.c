/* Capturing from a device: the capture loop. */
#include "capture.h"
#include "black.h"
#include "camera_ctrl.h"
#include "capture_mode.h"
#include "csi.h"
#include "csi_graph.h"
#include "deflicker.h"
#include "device.h"
#include "hwenc.h"
#include "input.h"
#include "local_feed.h"
#include "ndi_frames.h"
#include "ndi_send.h"
#include "pipeline.h"
#include "srt.h"
#include "srt_peer.h"
#include "status.h"
#include "thumb.h"
#include "worker.h"

#include <linux/videodev2.h>
#include <turbojpeg.h>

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

void run_device(struct input *in, NDIlib_send_instance_t send)
{
    int fd = open(in->device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        status(in, "waiting for device", NULL, 0, 0, 0);
        return;
    }
    struct capbuf cap[NCAP] = { 0 };
    int ncap = 0, started = 0;
    struct pipeline pl = { .in = in, .send = send, .next = 1, .df_next = 1, .pending = -1, .enc = { .fd = -1 },
                           .alt = { .fd = -1 } };
    bool ndi_started = false;
    pthread_mutex_init(&pl.mu, NULL);
    pthread_cond_init(&pl.cv, NULL);
    struct mode m;
    char mode_desc[64] = "";
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    bool streaming = false;
    uint64_t seq = 1; /* next frame number to hand out */
    struct csi csi = { .sd = -1 };
    char bus[64];

    if (csi_receiver(fd, bus, sizeof bus)) {
        const char *why = csi_setup(in->n, fd, bus, &csi, &m);
        if (strcmp(why ? why : "", in->csi_why)) { /* each change once, not every retry */
            if (why)
                LOG("input %d: %s", in->n, why);
            snprintf(in->csi_why, sizeof in->csi_why, "%s", why ? why : "");
        }
        if (why) {
            status(in, why, NULL, 0, 0, 0);
            thumb_unlink(in->n);
            goto out;
        }
        snprintf(mode_desc, sizeof mode_desc, "HDMI %dx%dp%.4g", m.w, m.h, (double)m.den / m.num);
    } else {
        if (!choose_mode(fd, in->mode_s, &m)) {
            status(in, "no usable video format", NULL, 0, 0, 0);
            goto out;
        }
        struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
        fmt.fmt.pix.width = m.w;
        fmt.fmt.pix.height = m.h;
        fmt.fmt.pix.pixelformat = m.fourcc;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
        if (xioctl(fd, VIDIOC_S_FMT, &fmt)) {
            status(in, "cannot set format", NULL, 0, 0, 0);
            goto out;
        }
        m.w = fmt.fmt.pix.width;
        m.h = fmt.fmt.pix.height;
        m.bpl = fmt.fmt.pix.bytesperline;
        struct v4l2_streamparm parm = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
        parm.parm.capture.timeperframe.numerator = m.num;
        parm.parm.capture.timeperframe.denominator = m.den;
        if (!xioctl(fd, VIDIOC_S_PARM, &parm) && parm.parm.capture.timeperframe.numerator) {
            m.num = parm.parm.capture.timeperframe.numerator;
            m.den = parm.parm.capture.timeperframe.denominator;
        }
        snprintf(mode_desc, sizeof mode_desc, "%.4s %dx%d@%.4g", (const char *)&m.fourcc, m.w, m.h,
                 (double)m.den / m.num);
        camera_flicker(in, fd);
    }
    if (m.bpl < m.w * 2)
        m.bpl = m.w * 2;
    if (in->w != m.w || in->h != m.h) {
        free(in->black); /* the black frame is made at the new size when needed */
        in->black = NULL;
    }
    in->w = m.w;
    in->h = m.h;
    in->fps_n = (int)m.den;
    in->fps_d = (int)m.num;
    if (!local_setup(in, m.w, m.h, LOCAL_422P, (int)m.den, (int)m.num))
        LOG("input %d: no shared memory for this device's own display: %s", in->n, strerror(errno));

    struct v4l2_requestbuffers req = { .count = NCAP, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (xioctl(fd, VIDIOC_REQBUFS, &req) || req.count < 2) {
        status(in, "cannot allocate capture buffers", mode_desc, 0, 0, 0);
        goto out;
    }
    for (ncap = 0; ncap < (int)req.count && ncap < NCAP; ncap++) {
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = ncap };
        if (xioctl(fd, VIDIOC_QUERYBUF, &b))
            break;
        cap[ncap].len = b.length;
        cap[ncap].start = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        if (cap[ncap].start == MAP_FAILED) {
            cap[ncap].start = NULL;
            break;
        }
        xioctl(fd, VIDIOC_QBUF, &b);
    }
    if (ncap < 2 || xioctl(fd, VIDIOC_STREAMON, &type)) {
        status(in, "cannot start capture", mode_desc, 0, 0, 0);
        goto out;
    }
    streaming = true;

    pl.m = m;
    const char *why = NULL; /* why an RTP or SRT input sends nothing */
    if (in->rtp || in->srt) {
        const char *what = in->rtp ? "H.264 RTP" : "H.264 SRT";
        if (in->rtp && in->r.fps != (double)m.den / m.num) { /* the SDP gives the frame rate: write it again */
            in->r.fps = (double)m.den / m.num;
            in->r.sps_len = 0;
        }
        if (!*enc_dev)
            why = in->rtp ? "not sent: H.264 RTP needs the hardware H.264 encoder of a Pi 3 or 4"
                          : "not sent: H.264 SRT needs the hardware H.264 encoder of a Pi 3 or 4";
        else if (in->rtp && in->r.fd < 0)
            why = "not sent: the RTP destination is not a valid address and port";
        else if (in->srt && !in->s.thr_on)
            why = in->s.state;
        else if (!(pl.hx = hwenc_open(&pl.enc, &m, NULL, what, in->n, in->kbps)))
            why = "not sent: the hardware H.264 encoder failed (see the log)";
        pl.rtp = pl.hx && in->rtp;
        pl.srt = pl.hx && in->srt;
        if (why)
            LOG("input %d: %s", in->n, why);
    } else if (in->hx && !*enc_dev) {
        LOG("input %d: NDI|HX needs the Pi's hardware H.264 encoder (none here) - sending Full NDI", in->n);
    } else if (in->hx && !ndi_target_bit_rate) {
        LOG("input %d: NDI|HX needs the NDI Advanced SDK - sending Full NDI", in->n);
    } else if (in->hx) {
        pl.hx = hwenc_open(&pl.enc, &m, send, "NDI|HX", in->n, 0);
    }
    pl.out_stride = pl.hx ? pl.enc.bpl : m.w * 2;
    if (in->deflicker_ms) {
        pl.df = df_new(&m, in->deflicker_ms, in->deflicker_strength);
        if (pl.df)
            LOG("input %d: deflicker (%s): each block's brightness averaged over %d frames", in->n,
                df_strengths[in->deflicker_strength].name, pl.df->win);
        else
            LOG("input %d: deflicker: not for a %dx%d picture", in->n, m.w, m.h);
    }
    set_picture_status(in, !in->deflicker_ms ? "" : pl.df ? "deflicker on" : "deflicker: not for this picture size");
    pl.nw = m.fourcc == V4L2_PIX_FMT_MJPEG && m.w * m.h >= 1280 * 720 ? (pl.hx ? 3 : 2) : 1;
    for (int i = 0; i < NOUT; i++)
        if (!(pl.out[i] = pl.hx ? pl.enc.in_map[i] : malloc((size_t)m.w * m.h * 4)))
            goto out;
    if (pthread_create(&pl.ndi_thr, NULL, ndi_thread, &pl))
        goto out;
    ndi_started = true;
    for (int i = 0; i < pl.nw; i++) {
        struct worker *wk = &pl.w[i];
        wk->pl = &pl;
        wk->planes = malloc((size_t)m.w * m.h * 2);
        if (m.fourcc == V4L2_PIX_FMT_MJPEG)
            wk->tj = tjInitDecompress();
        if (!wk->planes || (m.fourcc == V4L2_PIX_FMT_MJPEG && !wk->tj) ||
            pthread_create(&wk->thr, NULL, worker_thread, wk))
            goto out;
        started++;
    }
    if (in->rtp)
        LOG("input %d: %s from %s as H.264 RTP to %s (%d decoding thread%s)", in->n, mode_desc, in->device,
            in->rtp_dest, pl.nw, pl.nw == 1 ? "" : "s");
    else if (in->srt)
        LOG("input %d: %s from %s as H.264 SRT, %s (%d decoding thread%s)", in->n, mode_desc, in->device,
            in->s.shown, pl.nw, pl.nw == 1 ? "" : "s");
    else
        LOG("input %d: %s from %s as NDI%s \"%s\" (%d decoding thread%s)", in->n, mode_desc, in->device,
            pl.hx ? "|HX" : "", in->name, pl.nw, pl.nw == 1 ? "" : "s");
    status(in, "starting", mode_desc, 0, 0, 0);

    int timeouts = 0, cam = 0, log_cam = 0, log_sent = 0, log_ndi = 0, log_damaged = 0, conns = 0;
    bool idle = false, local = false;
    uint64_t t0 = now_ms(), t_log = t0, conns_checked = 0;
    while (running) {
        if (in->lf)
            STORE(in->lf->writer_ms, now_ms());
        /* A CSI-2 bridge also signals source changes (POLLPRI), on its own node or on the video node. */
        struct pollfd p[2] = { { .fd = fd, .events = POLLIN | (csi.sd == fd ? POLLPRI : 0) },
                               { .fd = csi.sd, .events = POLLPRI } };
        int np = csi.sd >= 0 && csi.sd != fd ? 2 : 1;
        int r = poll(p, np, 1000);
        if (r > 0 && csi.sd >= 0 && (p[np - 1].revents & POLLPRI) && csi_changed(&csi)) {
            LOG("input %d: the HDMI source changed", in->n);
            break; /* set up again for the new mode */
        }
        if (r == 0) {
            status(in, "no signal", mode_desc, 0, 0, 0);
            thumb_unlink(in->n);
            pipeline_drain(&pl, seq);
            ndi_wait_idle(&pl); /* send_black sends directly */
            send_black(in, send);
            if (local_wanted(in->lf) && in->lf_frames)
                local_black(in, &pl, seq++);
            if (++timeouts >= 5)
                break; /* re-open the device */
            continue;
        }
        if (r < 0 || (p[0].revents & (POLLERR | POLLHUP)))
            break;
        if (!(p[0].revents & POLLIN))
            continue;
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (xioctl(fd, VIDIOC_DQBUF, &b)) {
            if (errno == EAGAIN)
                continue;
            break;
        }
        timeouts = 0;
        cam++;
        /* The SDK encodes (full and preview stream) even with nobody connected: with no receivers,
         * skip decoding and sending altogether. That's most of the CPU (and heat) on a Pi 3. */
        uint64_t tnow = now_ms();
        if (send && tnow - conns_checked >= 250) {
            conns = ndi->send_get_no_connections(send, 0);
            conns_checked = tnow;
            pthread_mutex_lock(&pl.mu);
            pl.ndi_conns = conns;
            pthread_mutex_unlock(&pl.mu);
        }
        local = local_wanted(in->lf);
        /* RTP is sent whether or not anyone receives it; SRT knows its receivers (the offer's too). */
        int offered = in->offer ? srt_peers(&in->s) : 0;
        bool sending = conns > 0 || pl.rtp || (pl.srt && srt_peers(&in->s)) || offered;
        if (!sending && !local) {
            if (thumb_due(in)) /* nothing decodes it: the preview straight from the device's buffer */
                thumb_frame(in, &m, cap[b.index].start, b.bytesused);
            xioctl(fd, VIDIOC_QBUF, &b);
            idle = true;
        } else {
            if (idle)
                LOG("input %d: %s, sending", in->n, sending ? "receiver connected" : "shown on this device");
            idle = false;
            struct worker *wk = &pl.w[seq % pl.nw];
            pthread_mutex_lock(&pl.mu);
            while (wk->busy)
                pthread_cond_wait(&pl.cv, &pl.mu);
            pthread_mutex_unlock(&pl.mu);
            if (wk->cap < b.bytesused) {
                free(wk->src);
                wk->cap = b.bytesused;
                wk->src = malloc(wk->cap);
                if (!wk->src)
                    wk->cap = 0;
            }
            wk->len = wk->src ? b.bytesused : 0;
            if (wk->len)
                memcpy(wk->src, cap[b.index].start, wk->len);
            xioctl(fd, VIDIOC_QBUF, &b);
            wk->time = capture_time(&b.timestamp);
            wk->ndi = sending;
            wk->local = local;
            pthread_mutex_lock(&pl.mu);
            wk->seq = seq++;
            wk->busy = true;
            pthread_cond_broadcast(&pl.cv);
            pthread_mutex_unlock(&pl.mu);
        }

        uint64_t now = now_ms();
        if (now - t0 >= 2000) {
            char st[160];
            NDIlib_tally_t tally = { 0 };
            pthread_mutex_lock(&pl.mu);
            int frames = pl.frames, damaged = pl.damaged, sent = pl.ndi_sent, alt_sent = pl.alt_sent;
            pl.frames = pl.damaged = pl.ndi_sent = pl.alt_sent = 0;
            float df_peak = 0;
            int df_frames = 0;
            if (pl.df) {
                df_peak = pl.df->peak;
                df_frames = pl.df->frames;
                pl.df->peak = 0;
                pl.df->frames = 0;
            }
            pthread_mutex_unlock(&pl.mu);
            if (pl.df) {
                char d[64];
                if (!df_frames)
                    snprintf(d, sizeof d, "deflicker on");
                else if (df_peak < 0.02f)
                    snprintf(d, sizeof d, "deflicker on (steady picture)");
                else
                    snprintf(d, sizeof d, "deflicker evening out up to %.0f%%", df_peak * 100);
                set_picture_status(in, d);
            }
            double secs = (now - t0) / 1000.0;
            if (conns)
                ndi->send_get_tally(send, &tally, 0); /* a switcher (vMix, TriCaster...) has it on program/preview */
            if (why) {
                snprintf(st, sizeof st, "%s%s", why, local ? " (shown on this device)" : "");
            } else if (pl.rtp) {
                snprintf(st, sizeof st, "sending H.264 RTP to %s (%.0f fps)%s", in->rtp_dest, sent / secs,
                         local ? ", also shown on this device" : "");
            } else if (pl.srt) {
                char ss[128];
                srt_status(&in->s, ss, sizeof ss, sent / secs);
                snprintf(st, sizeof st, "%s%s", ss, local ? ", also shown on this device" : "");
            }
            else if (in->hx && ndi_eval_over)
                snprintf(st, sizeof st, "NDI|HX video stopped: 30-minute limit of the NDI Advanced SDK evaluation "
                                        "(sound goes on)");
            else if (conns)
                snprintf(st, sizeof st, "sending (%d receiver%s, %.0f fps over NDI)%s%s", conns, conns == 1 ? "" : "s",
                         sent / secs, local ? ", also shown on this device" : "",
                         tally.on_program ? " - ON AIR" : tally.on_preview ? " - on preview" : "");
            else if (offered)
                st[0] = 0; /* the offer's line below says it all */
            else if (local)
                snprintf(st, sizeof st, "shown on this device (no NDI receivers)");
            else
                snprintf(st, sizeof st, "ready (no receivers)");
            if (offered && !why) {
                size_t k = strlen(st);
                snprintf(st + k, sizeof st - k, "%ssending H.264 over SRT to %d PiNDI decoder%s (%.0f fps)%s",
                         k ? "; " : "", offered, offered == 1 ? "" : "s", alt_sent / secs,
                         !k && local ? ", also shown on this device" : "");
            }
            status(in, st, mode_desc, frames / secs, cam / secs, damaged);
            if (csi.sd >= 0) /* for the audio thread's status */
                STORE(in->hdmi_rate, csi_audio_rate(&csi));
            log_cam += cam;
            log_sent += frames;
            log_ndi += sent;
            log_damaged += damaged;
            cam = 0;
            t0 = now;
        }
        if (now - t_log >= 60000) {
            double secs = (now - t_log) / 1000.0;
            LOG("input %d: last %.0f s: camera %.1f fps, decoded %.1f fps, %s %.1f fps, %d damaged frame%s skipped",
                in->n, secs, log_cam / secs, log_sent / secs, pl.rtp ? "RTP" : pl.srt ? "SRT" : "NDI", log_ndi / secs,
                log_damaged, log_damaged == 1 ? "" : "s");
            if (pl.rtp) {
                LOG("input %d: H.264 RTP: %d keyframes", in->n, pl.enc.keys);
                pl.enc.keys = 0;
            } else if (pl.srt) {
                pthread_mutex_lock(&in->s.mu);
                uint64_t dropped = in->s.dropped;
                in->s.dropped = 0;
                pthread_mutex_unlock(&in->s.mu);
                LOG("input %d: H.264 SRT: %d keyframes, %d forced for new receivers, %llu messages dropped "
                    "(a receiver's send buffer was full)", in->n, pl.enc.keys, pl.enc.forced,
                    (unsigned long long)dropped);
                pl.enc.keys = pl.enc.forced = 0;
            } else if (pl.hx) {
                LOG("input %d: NDI|HX: %d keyframes, %d forced for new receivers", in->n, pl.enc.keys, pl.enc.forced);
                pl.enc.keys = pl.enc.forced = 0;
            }
            if (in->offer && offered) {
                pthread_mutex_lock(&in->s.mu);
                uint64_t dropped = in->s.dropped;
                in->s.dropped = 0;
                pthread_mutex_unlock(&in->s.mu);
                LOG("input %d: H.264 over SRT to %d PiNDI decoder%s, %llu messages dropped", in->n, offered,
                    offered == 1 ? "" : "s", (unsigned long long)dropped);
            }
            log_cam = log_sent = log_ndi = log_damaged = 0;
            t_log = now;
        }
    }
out:
    if (started)
        pipeline_drain(&pl, seq);
    if (ndi_started)
        ndi_wait_idle(&pl); /* NDI is done with our buffers after this */
    pthread_mutex_lock(&pl.mu);
    pl.quit = true;
    pthread_cond_broadcast(&pl.cv);
    pthread_mutex_unlock(&pl.mu);
    for (int i = 0; i < started; i++)
        pthread_join(pl.w[i].thr, NULL);
    if (ndi_started)
        pthread_join(pl.ndi_thr, NULL);
    if (pl.hx)
        memset(pl.out, 0, sizeof pl.out); /* the encoder's buffers */
    hwenc_close(&pl.enc);
    hwenc_close(&pl.alt);
    for (int i = 0; i < MAX_WORKERS; i++) {
        if (pl.w[i].tj)
            tjDestroy(pl.w[i].tj);
        free(pl.w[i].src);
        free(pl.w[i].planes);
    }
    for (int i = 0; i < NOUT; i++)
        free(pl.out[i]);
    free(pl.df);
    if (streaming)
        xioctl(fd, VIDIOC_STREAMOFF, &type);
    for (int i = 0; i < ncap; i++)
        if (cap[i].start)
            munmap(cap[i].start, cap[i].len);
    csi_close(&csi, fd);
    close(fd);
    if (running && streaming) /* else the reason it didn't start stays in the status */
        status(in, "device lost, retrying", mode_desc, 0, 0, 0);
}
