/* Playing an output's H.264 RTP stream (rtp://group:port): video on port, RTCP on port + 1, L16 sound on
 * port + 2. */
#include "rtp.h"
#include "audio_out.h"
#include "frame.h"
#include "h264_rx.h"
#include "hwdec_stream.h"
#include "output.h"
#include "pacing.h"
#include "play_watch.h"
#include "rtp_depack.h"
#include "rtp_net.h"
#include "share.h"
#include "status.h"

enum { RTP_ACAP = 4800 }; /* 100 ms per channel */

struct rtp_play {
    struct output *o;
    struct h264_rx r;
    uint32_t group;
    int port;
    char src[160], from_s[64], vid[64];
    float *abuf;
    uint8_t *pkt;
    uint64_t splash_at; /* the previous stream's picture stays up until then, or the first picture */
    uint64_t start, last_stats, last_video, last_open, last_fps, pictures, stat_pictures, stat_packets;
    unsigned fps_pictures;
    bool got, warned;
};

/* Sockets: at the start, again after a failure (the network isn't up yet, the port is taken), and
 * after 10 s without video (joining the group again, in case a switch forgot it). False: none yet. */
static bool rtp_open(struct rtp_play *p, uint64_t now)
{
    struct h264_rx *r = &p->r;
    bool reopen = r->vfd >= 0 && now - p->last_video > 10000 && now - p->last_open > 10000;
    if (!(r->vfd < 0 && now - p->last_open >= 2000) && !reopen)
        return true;
    for (int *fd = &r->vfd; fd <= &r->afd; fd++) {
        if (*fd >= 0)
            close(*fd);
        *fd = -1;
    }
    p->last_open = now;
    r->vfd = rtp_socket(p->group, p->port);
    if (r->vfd < 0) {
        /* No route for the group yet: the network isn't up (boot). Anything else: the port is taken. */
        bool no_net = errno == ENODEV || errno == ENETUNREACH || errno == EADDRNOTAVAIL;
        if (!p->warned)
            LOG("rtp: output %d: cannot receive on port %d: %s (trying again)", p->o->n, p->port, strerror(errno));
        p->warned = true;
        char st[64];
        snprintf(st, sizeof st, "cannot receive on port %d", p->port);
        status_set(p->o, no_net ? "waiting for network" : st, no_net ? "" : p->src, "", "");
        usleep(100000);
        return false;
    }
    p->warned = false;
    r->cfd = rtp_socket(p->group, p->port + 1);
    r->afd = rtp_socket(p->group, p->port + 2); /* also without audio here: outputs following this one may play it */
    return true;
}

/* The pictures in one video packet (more than one when an access unit ends in it). */
static void rtp_pictures(struct rtp_play *p, ssize_t n, uint64_t recv_us, uint64_t now)
{
    struct output *o = p->o;
    int res;
    while ((res = depack_packet(&p->r.dp, p->pkt, (size_t)n)) != RTP_NONE) {
        bool shown;
        if (h264_picture(o, &p->r, "H.264 RTP", "rtp", p->src, p->from_s, p->vid, sizeof p->vid,
                         rtp_sent(&p->r, p->r.dp.ts), recv_us, &shown)) {
            p->pictures++;
            p->fps_pictures++;
            if (!p->got) {
                LOG("rtp: output %d: first picture after %llu ms", o->n, (unsigned long long)(now - p->start));
                share_set_lost(o, false);
            }
            p->got = true;
            p->splash_at = 0;
            status_set(o, shown ? "playing" : "cannot display (format)", p->src, p->from_s, p->vid);
        } else {
            status_set(o, "cannot decode H.264 here", p->src, p->from_s, "");
        }
        if (res == RTP_AU)
            break;
    }
}

/* Everything waiting, before decoding anything. */
static void rtp_video(struct rtp_play *p, uint64_t recv_us, uint64_t now)
{
    for (int k = 0; k < 512 && p->r.vfd >= 0; k++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(p->r.vfd, p->pkt, 65536, 0, (struct sockaddr *)&from, &fl);
        if (n < 0)
            break;
        if (!rtp_from_ok(p->o, &from))
            continue;
        p->stat_packets++;
        if (!p->last_video || now - p->last_video > 1000) { /* the sender (again) */
            char a[INET_ADDRSTRLEN] = "";
            inet_ntop(AF_INET, &from.sin_addr, a, sizeof a);
            snprintf(p->from_s, sizeof p->from_s, "%s:%d", a, ntohs(from.sin_port));
            if (!p->got)
                status_set(p->o, "connecting", p->src, p->from_s, "");
        }
        p->last_video = now;
        rtp_pictures(p, n, recv_us, now);
    }
}

/* Sender reports (RTCP) and sound. */
static void rtp_side(struct rtp_play *p, const struct pollfd *pf, bool audio_on)
{
    struct h264_rx *r = &p->r;
    if (r->cfd >= 0 && (pf[1].revents & POLLIN))
        for (int k = 0; k < 16; k++) {
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(r->cfd, p->pkt, 65536, 0, (struct sockaddr *)&from, &fl);
            if (n < 0)
                break;
            if (rtp_from_ok(p->o, &from))
                rtp_rtcp(r, p->pkt, (size_t)n);
        }
    if (r->afd >= 0 && (pf[2].revents & POLLIN))
        rtp_audio(p->o, r, p->abuf, RTP_ACAP, audio_on);
}

/* The frame rate as received (every 2 s), lost after RTP_LOST_MS without video, and the statistics. */
static void rtp_watch(struct rtp_play *p, bool audio_on, int stats_ms, uint64_t now)
{
    struct output *o = p->o;
    if (now - p->last_fps >= 2000) {
        snprintf(p->vid, sizeof p->vid, "%dx%d %.2f fps", p->r.w, p->r.h,
                 p->fps_pictures * 1000.0 / (double)(now - p->last_fps));
        p->fps_pictures = 0;
        p->last_fps = now;
        play_share(o, p->from_s, p->vid);
    }
    if (p->got && now - p->last_video > RTP_LOST_MS) {
        LOG("rtp: output %d: lost %s", o->n, p->src);
        p->got = false;
        p->r.dp.resync = true;
        p->r.hw.need_key = true;
        play_lost(o, audio_on);
    }
    if (stats_ms > 0 && now - p->last_stats >= (uint64_t)stats_ms) {
        LOG("rtp: output %d: %llu packets, %llu lost, %llu pictures in %.0f s%s", o->n,
            (unsigned long long)p->stat_packets, (unsigned long long)p->r.dp.lost,
            (unsigned long long)(p->pictures - p->stat_pictures), (now - p->last_stats) / 1000.0,
            (p->r.hw_on && p->r.hw.need_key) || p->r.dp.resync ? ", waiting for a keyframe" : "");
        p->stat_packets = 0;
        p->r.dp.lost = 0;
        p->stat_pictures = p->pictures;
        p->last_stats = now;
    }
}

/* Receive the output's RTP stream until it is switched (returns switch_poll's result), or the display
 * goes away (0). splash_at: the previous stream's picture stays up until then, or the first frame. */
int rtp_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on, int stats_ms,
             uint64_t splash_at)
{
    struct rtp_play p = { .o = o, .r = { .vfd = -1, .cfd = -1, .afd = -1, .hw = { .fd = -1 }, .dp.resync = true },
                          .splash_at = splash_at };
    snprintf(p.src, sizeof p.src, "%s", o->target);
    if (!rtp_url(p.src, &p.group, &p.port))
        return 0;
    p.r.dp.buf = malloc(RTP_HEADROOM + RTP_MAX_AU + RTP_PAD);
    p.r.dp.au = p.r.dp.buf + RTP_HEADROOM;
    p.abuf = malloc(RTP_ACAP * 2 * sizeof(float));
    p.pkt = malloc(65536);
    p.start = p.last_stats = p.last_fps = now_ms();
    struct play_watch w = { .switch_seen = switch_seen, .find = find };
    int ret = 0;
    LOG("rtp: output %d: receiving %s", o->n, p.src);
    status_set(o, "searching", "", "", "");
    share_set_lost(o, true); /* until the first picture */
    while (running && p.r.dp.buf && p.abuf && p.pkt) {
        uint64_t now = now_ms();
        if (!play_watch(o, &w, now, &ret))
            break;
        if (p.splash_at && !p.got && now >= p.splash_at) {
            request_splash(o);
            p.splash_at = 0;
        }
        if (!rtp_open(&p, now))
            continue;
        struct pollfd pf[3] = { { .fd = p.r.vfd, .events = POLLIN }, { .fd = p.r.cfd, .events = POLLIN },
                                { .fd = p.r.afd, .events = POLLIN } };
        poll(pf, 3, p.r.hw_on && p.r.hw.fed > p.r.hw.decoded ? 4 : 20);
        uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
        now = now_ms();
        rtp_video(&p, recv_us, now);
        if (p.r.hw_on)
            hwdec_poll(o, &p.r.hw, 0);
        rtp_side(&p, pf, audio_on);
        if (audio_on)
            play_no_audio(o, p.got, p.start, now);
        rtp_watch(&p, audio_on, stats_ms, now);
    }
    h264_rx_close(o, &p.r);
    audio_close(o);
    free(p.r.dp.buf);
    free(p.abuf);
    free(p.pkt);
    return ret;
}
