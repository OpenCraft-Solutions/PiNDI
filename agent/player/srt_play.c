/* Playing a stream over SRT: an output's own srt:// stream, or a PiNDI sender's offer. */
#include "srt.h"
#include "srt_session.h"
#include "adec.h"
#include "audio_out.h"
#include "frame.h"
#include "h264_rx.h"
#include "hwdec_stream.h"
#include "output.h"
#include "pacing.h"
#include "play_watch.h"
#include "rtp_net.h"
#include "share.h"
#include "source_switch.h"
#include "srt_rx.h"
#include "status.h"
#include "ts_demux.h"


/* An address that can't be used, or no libsrt: nothing to do until the stream is switched. */
static int srt_unusable(struct output *o, uint64_t *switch_seen, bool url_ok, const char *src, const char *err)
{
    int ret = 0;
    if (!url_ok)
        LOG("srt: output %d: \"%s\": %s", o->n, src, err);
    status_set(o, url_ok ? "cannot receive SRT: libsrt is not installed" : "cannot use this SRT address", src, "",
               "");
    while (running && !ret) {
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        pthread_mutex_unlock(&o->lock);
        if (!usable)
            break;
        ret = switch_poll(o, switch_seen);
        usleep(300000);
    }
    return ret;
}

static struct srt_rx *srt_rx_new(struct output *o, const char *src, bool audio_on, uint64_t splash_at)
{
    static struct srt_rx zero;
    struct srt_rx *x = malloc(sizeof *x);
    if (!x)
        return NULL;
    *x = zero;
    x->r.vfd = x->r.cfd = x->r.afd = -1;
    x->r.hw.fd = -1;
    x->r.dp.buf = malloc(RTP_HEADROOM + RTP_MAX_AU + RTP_PAD);
    x->r.dp.au = x->r.dp.buf + RTP_HEADROOM;
    x->r.dp.resync = true; /* from the first keyframe */
    x->t.abuf = malloc(TS_PES_MAX);
    x->abuf = malloc(SRT_ACAP * 8 * sizeof(float));
    x->t.pmt_pid = x->t.v.pid = x->t.a.pid = -1;
    x->o = o;
    x->src = src;
    x->audio_on = audio_on;
    x->splash_at = splash_at;
    x->start = now_ms();
    return x;
}

static void srt_play_free(struct srt_play *p)
{
    forward_none(p->o);
    if (p->sock >= 0)
        srt.close(p->sock);
    if (p->lsock >= 0)
        srt.close(p->lsock);
    if (p->eid >= 0)
        srt.epoll_release(p->eid);
    if (p->x) {
        h264_rx_close(p->o, &p->x->r);
        adec_close(&p->x->aac);
        free(p->x->r.dp.buf);
        free(p->x->t.abuf);
        free(p->x->abuf);
    }
    audio_close(p->o);
    free(p->x);
    free(p->msg);
}

/* Up to 20 ms for something to arrive (4 while the hardware decoder has pictures in flight). */
static uint64_t srt_wait(struct srt_play *p)
{
    int rd[4], rn = 4, ready = 0;
    int wait = p->x->r.hw_on && p->x->r.hw.fed > p->x->r.hw.decoded ? 4 : 20;
    if (p->in_eid > 0)
        ready = srt.epoll_wait(p->eid, rd, &rn, NULL, NULL, wait, NULL, NULL, NULL, NULL);
    else
        usleep((useconds_t)wait * 1000);
    p->lsock_ready = false;
    for (int i = 0; ready > 0 && i < rn && i < 4; i++)
        p->lsock_ready |= p->lsock >= 0 && rd[i] == p->lsock;
    return clock_us(CLOCK_MONOTONIC);
}

/* Everything waiting, before decoding anything. */
static void srt_read(struct srt_play *p, uint64_t recv_us, uint64_t now)
{
    struct output *o = p->o;
    for (int k = 0; k < 256 && p->connected; k++) {
        int n = srt.recvmsg(p->sock, (char *)p->msg, 1500);
        if (n > 0) {
            p->stat_bytes += (uint64_t)n;
            srt_message(p->x, p->msg, (size_t)n, recv_us, now);
            continue;
        }
        /* Nothing waiting, else the connection is gone (a sender that is gone stops its keepalives:
         * broken after SRT's peer idle timeout, 5 s). */
        if (n < 0 && srt.getlasterror(NULL) / 1000 == 6)
            break;
        LOG("srt: output %d: %s disconnected", o->n, p->x->from);
        forward_none(o);
        srt.close(p->sock);
        p->sock = -1;
        p->in_eid--;
        p->connected = false;
        if (p->offer) /* the sender went, or was full: NDI finds it again */
            p->ret = -1;
        ts_reset(&p->x->t);
        p->x->r.dp.resync = true;
        p->next_try = p->u.listen ? now : now + 1000;
        break;
    }
}

/* False: an offer with no picture within 6 s, given up (ret -1): NDI does better. */
static bool srt_checks(struct srt_play *p, uint64_t now)
{
    struct output *o = p->o;
    struct srt_rx *x = p->x;
    if (p->offer && !x->got && now - x->start > 6000) {
        LOG("srt: output %d: no picture from %s in 6 s", o->n, *x->from ? x->from : p->src);
        p->ret = -1;
        return false;
    }
    if (x->r.hw_on)
        hwdec_poll(o, &x->r.hw, 0);
    if (p->audio_on)
        play_no_audio(o, x->got, x->start, now);
    if (p->connected && x->t.v.pid < 0 && x->t.video_type && !x->got) {
        char st[64];
        snprintf(st, sizeof st, "cannot decode %s here",
                 x->t.video_type == 0x24 ? "HEVC (H.265)" : x->t.video_type == 0x10 ? "MPEG-4 video" : "MPEG-2 video");
        status_set(o, st, p->src, x->from, "");
    }
    return true;
}

static void srt_stats(struct srt_play *p, uint64_t now)
{
    struct srt_rx *x = p->x;
    union { struct srt_stats_head h; uint8_t all[2048]; } st = { 0 };
    if (p->connected && srt.bstats(p->sock, &st, 0) >= 0) {
        LOG("srt: output %d: %.1f Mbit/s, %d packets lost, %d resent, %d too late, %llu TS gaps, "
            "%llu pictures in %.0f s%s", p->o->n, p->stat_bytes * 8 / 1e3 / (double)(now - p->last_stats),
            st.h.rcv_loss - p->prev.rcv_loss, st.h.retrans - p->prev.retrans, st.h.rcv_drop - p->prev.rcv_drop,
            (unsigned long long)x->t.cc_errors, (unsigned long long)(x->pictures - p->stat_pictures),
            (now - p->last_stats) / 1000.0,
            (x->r.hw_on && x->r.hw.need_key) || x->r.dp.resync ? ", waiting for a keyframe" : "");
        p->prev = st.h;
    }
    x->t.cc_errors = 0;
    p->stat_bytes = 0;
    p->stat_pictures = x->pictures;
    p->last_stats = now;
}

/* The frame rate as received (every 2 s), lost after RTP_LOST_MS without video, and the statistics. False: an
 * offer lost, given up (ret -1). */
static bool srt_watch(struct srt_play *p, uint64_t now)
{
    struct output *o = p->o;
    struct srt_rx *x = p->x;
    if (now - p->last_fps >= 2000) {
        if (p->last_fps)
            snprintf(x->vid, sizeof x->vid, "%dx%d %.2f fps", x->r.w, x->r.h,
                     x->fps_pictures * 1000.0 / (double)(now - p->last_fps));
        x->fps_pictures = 0;
        p->last_fps = now;
        play_share(o, x->from, x->vid);
    }
    if (x->got && now - x->last_video > RTP_LOST_MS) {
        LOG("srt: output %d: lost %s", o->n, p->src);
        if (p->offer) {
            p->ret = -1;
            return false;
        }
        x->got = false;
        x->r.dp.resync = true;
        x->r.hw.need_key = true;
        play_lost(o, p->audio_on);
    }
    if (p->stats_ms > 0 && now - p->last_stats >= (uint64_t)p->stats_ms)
        srt_stats(p, now);
    return true;
}

/* Receive an SRT stream (url: the output's own srt:// stream, or a PiNDI sender's offer) until it is switched
 * (returns switch_poll's result), or the display goes away (0). splash_at: the previous stream's picture stays
 * up until then, or the first frame. shown: the name in the status (NULL: from the url). offer: a PiNDI
 * sender's offer, taken instead of its NDI stream: given up (-1) when it fails, so NDI takes over again. */
int srt_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on, int stats_ms,
             uint64_t splash_at, const char *url, const char *shown, bool offer)
{
    char src[200];
    if (shown)
        snprintf(src, sizeof src, "%s", shown);
    else
        stream_shown(url, src, sizeof src);
    struct srt_play p = { .o = o, .src = src, .offer = offer, .audio_on = audio_on, .stats_ms = stats_ms,
                          .sock = -1, .lsock = -1 };
    const char *err;
    bool url_ok = srt_parse(url, &p.u, &err), lib_ok = url_ok && srt_load();
    if (offer && (!url_ok || !lib_ok))
        return -1;
    if (!url_ok || !lib_ok)
        return srt_unusable(o, switch_seen, url_ok, src, err);
    p.x = srt_rx_new(o, src, audio_on, splash_at);
    p.msg = malloc(1500);
    p.eid = srt.epoll_create();
    p.last_stats = now_ms();
    struct play_watch w = { .switch_seen = switch_seen, .find = find };
    LOG("srt: output %d: %s %s", o->n, p.u.listen ? "listening at" : "calling", src);
    status_set(o, "searching", "", "", "");
    share_set_lost(o, true); /* until the first picture */
    while (running && p.x && p.msg && p.x->r.dp.buf && p.x->t.abuf && p.x->abuf && p.eid >= 0) {
        uint64_t now = now_ms();
        if (!play_watch(o, &w, now, &p.ret))
            break;
        if (p.x->splash_at && !p.x->got && now >= p.x->splash_at) {
            request_splash(o);
            p.x->splash_at = 0;
        }
        if (p.sock < 0 && p.lsock < 0 && now >= p.next_try) {
            if (p.u.listen)
                srt_listen_start(&p, now);
            else
                srt_call(&p, now);
        }
        if (p.lsock >= 0 && p.lsock_ready)
            srt_take_caller(&p);
        if (p.sock >= 0 && !p.connected && !srt_call_state(&p, now))
            break;
        uint64_t recv_us = srt_wait(&p);
        now = now_ms();
        srt_read(&p, recv_us, now);
        if (p.ret || !srt_checks(&p, now) || !srt_watch(&p, now))
            break;
    }
    srt_play_free(&p);
    return p.ret;
}
