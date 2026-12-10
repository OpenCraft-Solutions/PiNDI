/* Receiving H.264 and L16 sound over RTP. */
#include "rtp.h"
#include "audio_out.h"
#include "audio_play.h"
#include "frame.h"
#include "h264_rx.h"
#include "hwdec_stream.h"
#include "output.h"
#include "pacing.h"
#include "rtp_depack.h"
#include "rtp_net.h"
#include "share.h"
#include "source_switch.h"
#include "status.h"

/* Is the packet from the output's source IP (if it has one)? */
bool rtp_from_ok(struct output *o, const struct sockaddr_in *from)
{
    struct in_addr want;
    return !*o->source_ip || inet_pton(AF_INET, o->source_ip, &want) != 1 || want.s_addr == from->sin_addr.s_addr;
}

/* RTCP: the video sender's report ties its timestamps to its wall clock. */
static void rtp_rtcp(struct h264_rx *r, const uint8_t *p, size_t n)
{
    while (n >= 4 && (p[0] >> 6) == 2) {
        size_t len = ((size_t)p[2] << 8 | p[3]) * 4 + 4;
        if (len > n)
            return;
        if (p[1] == 200 && len >= 28 && (!r->dp.seq_known || get32(p + 4) == r->dp.ssrc)) {
            uint64_t secs = get32(p + 8), frac = get32(p + 12);
            if (secs > 2208988800u) {
                r->sr_ntp = (int64_t)(secs - 2208988800u) * 10000000 + (int64_t)((frac * 10000000) >> 32);
                r->sr_rtp = get32(p + 16);
                r->sr_ssrc = get32(p + 4);
            }
        }
        p += len;
        n -= len;
    }
}

/* A picture's capture time (100 ns UTC) from the last sender report, else INT64_MAX. */
static int64_t rtp_sent(const struct h264_rx *r, uint32_t ts)
{
    if (!r->sr_ntp || r->sr_ssrc != r->dp.ssrc)
        return INT64_MAX;
    return r->sr_ntp + (int64_t)(int32_t)(ts - r->sr_rtp) * 10000000 / 90000;
}

/* Audio packets waiting on afd, played as one frame. */
/* (Received whether or not this output plays it, play: outputs following it may.) */
static void rtp_audio(struct output *o, struct h264_rx *r, float *abuf, size_t cap, bool play)
{
    uint8_t pkt[2048];
    size_t got = 0;
    int rate = 48000, ch = 2;
    for (int k = 0; k < 64; k++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(r->afd, pkt, sizeof pkt, 0, (struct sockaddr *)&from, &fl);
        size_t off, len;
        if (n < 0)
            break;
        if (!rtp_from_ok(o, &from) || !rtp_header(pkt, (size_t)n, &off, &len))
            continue;
        int pt = pkt[1] & 0x7f;
        int prate = pt == 10 || pt == 11 ? 44100 : 48000, pch = pt == 11 ? 1 : 2;
        uint32_t ts = get32(pkt + 4);
        r->audio_ts += r->audio_known ? (uint64_t)(int64_t)(int32_t)(ts - r->audio_last) : 0;
        r->audio_last = ts;
        r->audio_known = true;
        if (got && (prate != rate || pch != ch))
            break; /* the format changed: play what we have (the rest waits for the next call) */
        rate = prate;
        ch = pch;
        size_t frames = len / (2 * (size_t)ch);
        if (frames > cap - got)
            frames = cap - got;
        for (size_t i = 0; i < frames; i++)
            for (int c = 0; c < ch; c++) {
                const uint8_t *s = pkt + off + (i * (size_t)ch + (size_t)c) * 2;
                abuf[(size_t)c * cap + got + i] = (int16_t)(s[0] << 8 | s[1]) / 32768.0f;
            }
        got += frames;
        if (got == cap)
            break;
    }
    if (!got)
        return;
    NDIlib_audio_frame_v3_t a = {
        .sample_rate = rate, .no_channels = ch, .no_samples = (int)got,
        .timestamp = (int64_t)(r->audio_ts * 10000000 / (uint64_t)rate),
        .FourCC = NDIlib_FourCC_audio_type_FLTP, .p_data = (uint8_t *)abuf,
        .channel_stride_in_bytes = (int)(cap * sizeof(float)),
    };
    if (play)
        audio_play(o, &a);
    share_audio(o, &a);
}

/* Receive the output's RTP stream until it is switched (returns switch_poll's result), or the display
 * goes away (0). splash_at: the previous stream's picture stays up until then, or the first frame. */
int rtp_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on,
                    int stats_ms, uint64_t splash_at)
{
    uint32_t group;
    int port;
    char src[160];
    snprintf(src, sizeof src, "%s", o->target);
    if (!rtp_url(src, &group, &port))
        return 0;
    struct h264_rx r = { .vfd = -1, .cfd = -1, .afd = -1, .hw = { .fd = -1 }, .dp.resync = true };
    r.dp.buf = malloc(RTP_HEADROOM + RTP_MAX_AU + RTP_PAD);
    r.dp.au = r.dp.buf + RTP_HEADROOM;
    enum { ACAP = 4800 }; /* 100 ms per channel */
    float *abuf = malloc(ACAP * 2 * sizeof(float));
    uint8_t *pkt = malloc(65536);
    char from_s[64] = "", vid[64] = "";
    uint64_t start = now_ms(), last_switch = 0, last_sources = 0, last_stats = start, last_video = 0, last_open = 0;
    uint64_t last_fps = start, pictures = 0, stat_pictures = 0, stat_packets = 0;
    unsigned fps_pictures = 0;
    bool got = false, warned = false;
    int ret = 0;
    LOG("rtp: output %d: receiving %s", o->n, src);
    status_set(o, "searching", "", "", "");
    share_set_lost(o, true); /* until the first picture */
    while (running && r.dp.buf && abuf && pkt) {
        uint64_t now = now_ms();
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        pthread_mutex_unlock(&o->lock);
        if (!usable)
            break;
        if (now - last_switch >= 300) {
            last_switch = now;
            if ((ret = switch_poll(o, switch_seen)))
                break;
        }
        if (find && sources_owner(o) && now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            sources_publish(srcs, count);
            last_sources = now;
        }
        if (splash_at && !got && now >= splash_at) {
            request_splash(o);
            splash_at = 0;
        }
        /* Sockets: at the start, again after a failure (the network isn't up yet, the port is taken), and
         * after 10 s without video (joining the group again, in case a switch forgot it). */
        bool reopen = r.vfd >= 0 && now - last_video > 10000 && now - last_open > 10000;
        if ((r.vfd < 0 && now - last_open >= 2000) || reopen) {
            for (int *fd = &r.vfd; fd <= &r.afd; fd++) {
                if (*fd >= 0)
                    close(*fd);
                *fd = -1;
            }
            last_open = now;
            r.vfd = rtp_socket(group, port);
            if (r.vfd < 0) {
                /* No route for the group yet: the network isn't up (boot). Anything else: the port is taken. */
                bool no_net = errno == ENODEV || errno == ENETUNREACH || errno == EADDRNOTAVAIL;
                if (!warned)
                    LOG("rtp: output %d: cannot receive on port %d: %s (trying again)", o->n, port, strerror(errno));
                warned = true;
                char st[64];
                snprintf(st, sizeof st, "cannot receive on port %d", port);
                status_set(o, no_net ? "waiting for network" : st, no_net ? "" : src, "", "");
                usleep(100000);
                continue;
            }
            warned = false;
            r.cfd = rtp_socket(group, port + 1);
            r.afd = rtp_socket(group, port + 2); /* also without audio here: outputs following this one may play it */
        }

        struct pollfd pf[3] = { { .fd = r.vfd, .events = POLLIN }, { .fd = r.cfd, .events = POLLIN },
                                { .fd = r.afd, .events = POLLIN } };
        poll(pf, 3, r.hw_on && r.hw.fed > r.hw.decoded ? 4 : 20);
        uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
        now = now_ms();

        for (int k = 0; k < 512 && r.vfd >= 0; k++) { /* everything waiting, before decoding anything */
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(r.vfd, pkt, 65536, 0, (struct sockaddr *)&from, &fl);
            if (n < 0)
                break;
            if (!rtp_from_ok(o, &from))
                continue;
            stat_packets++;
            if (!last_video || now - last_video > 1000) { /* the sender (again) */
                char a[INET_ADDRSTRLEN] = "";
                inet_ntop(AF_INET, &from.sin_addr, a, sizeof a);
                snprintf(from_s, sizeof from_s, "%s:%d", a, ntohs(from.sin_port));
                if (!got)
                    status_set(o, "connecting", src, from_s, "");
            }
            last_video = now;
            int res;
            while ((res = depack_packet(&r.dp, pkt, (size_t)n)) != RTP_NONE) {
                bool shown;
                if (h264_picture(o, &r, "H.264 RTP", "rtp", src, from_s, vid, sizeof vid, rtp_sent(&r, r.dp.ts),
                                 recv_us, &shown)) {
                    pictures++;
                    fps_pictures++;
                    if (!got) {
                        LOG("rtp: output %d: first picture after %llu ms", o->n, (unsigned long long)(now - start));
                        share_set_lost(o, false);
                    }
                    got = true;
                    splash_at = 0;
                    status_set(o, shown ? "playing" : "cannot display (format)", src, from_s, vid);
                } else {
                    status_set(o, "cannot decode H.264 here", src, from_s, "");
                }
                if (res == RTP_AU)
                    break;
            }
        }
        if (r.hw_on)
            hwdec_poll(o, &r.hw, 0);
        if (r.cfd >= 0 && (pf[1].revents & POLLIN))
            for (int k = 0; k < 16; k++) {
                struct sockaddr_in from;
                socklen_t fl = sizeof from;
                ssize_t n = recvfrom(r.cfd, pkt, 65536, 0, (struct sockaddr *)&from, &fl);
                if (n < 0)
                    break;
                if (rtp_from_ok(o, &from))
                    rtp_rtcp(&r, pkt, (size_t)n);
            }
        if (r.afd >= 0 && (pf[2].revents & POLLIN))
            rtp_audio(o, &r, abuf, ACAP, audio_on);
        if (audio_on && got && o->au.last_frame + 3000 < now && now - start > 3000 && o->au.pcm) {
            audio_close(o);
            audio_info(o, "no audio in this stream");
        }

        if (now - last_fps >= 2000) { /* the frame rate as received */
            snprintf(vid, sizeof vid, "%dx%d %.2f fps", r.w, r.h, fps_pictures * 1000.0 / (double)(now - last_fps));
            fps_pictures = 0;
            last_fps = now;
            pthread_mutex_lock(&share_mu);
            snprintf(o->share_url, sizeof o->share_url, "%s", from_s);
            snprintf(o->share_video, sizeof o->share_video, "%s", vid);
            pthread_mutex_unlock(&share_mu);
        }
        if (got && now - last_video > RTP_LOST_MS) {
            LOG("rtp: output %d: lost %s", o->n, src);
            share_set_lost(o, true);
            got = false;
            r.dp.resync = true;
            r.hw.need_key = true;
            request_splash(o);
            audio_close(o);
            if (audio_on)
                audio_info(o, "");
            status_set(o, "searching", "", "", "");
        }
        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            LOG("rtp: output %d: %llu packets, %llu lost, %llu pictures in %.0f s%s", o->n,
                (unsigned long long)stat_packets, (unsigned long long)r.dp.lost,
                (unsigned long long)(pictures - stat_pictures), (now - last_stats) / 1000.0,
                (r.hw_on && r.hw.need_key) || r.dp.resync ? ", waiting for a keyframe" : "");
            stat_packets = 0;
            r.dp.lost = 0;
            stat_pictures = pictures;
            last_stats = now;
        }
    }
    h264_rx_close(o, &r);
    audio_close(o);
    free(r.dp.buf);
    free(abuf);
    free(pkt);
    return ret;
}
