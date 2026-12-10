/* Receiving a stream over SRT. */
#include "srt.h"
#include "adec.h"
#include "audio_out.h"
#include "device.h"
#include "frame.h"
#include "h264_rx.h"
#include "hwdec_stream.h"
#include "output.h"
#include "pacing.h"
#include "rtp.h"
#include "rtp_net.h"
#include "share.h"
#include "source_switch.h"
#include "srt_lib.h"
#include "srt_rx.h"
#include "srt_url.h"
#include "status.h"
#include "ts_demux.h"

/* Receive an SRT stream (url: the output's own srt:// stream, or a PiNDI sender's offer) until it is switched
 * (returns switch_poll's result), or the display goes away (0). splash_at: the previous stream's picture stays
 * up until then, or the first frame. shown: the name in the status (NULL: from the url). offer: a PiNDI
 * sender's offer, taken instead of its NDI stream: given up (-1) when it fails, so NDI takes over again. */
int srt_play(struct output *o, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on,
                    int stats_ms, uint64_t splash_at, const char *url, const char *shown, bool offer)
{
    char src[200];
    if (shown)
        snprintf(src, sizeof src, "%s", shown);
    else
        stream_shown(url, src, sizeof src);
    struct srt_url u;
    const char *err;
    bool url_ok = srt_parse(url, &u, &err), lib_ok = url_ok && srt_load();
    int ret = 0;
    if (offer && (!url_ok || !lib_ok))
        return -1;
    if (!url_ok || !lib_ok) { /* nothing to do until the stream is switched */
        if (!url_ok)
            LOG("srt: output %d: \"%s\": %s", o->n, src, err);
        status_set(o, url_ok ? "cannot receive SRT: libsrt is not installed" : "cannot use this SRT address", src,
                   "", "");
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
    static struct srt_rx zero;
    struct srt_rx *x = malloc(sizeof *x);
    uint8_t *msg = malloc(1500);
    if (x) {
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
    }
    int sock = -1, lsock = -1, eid = srt.epoll_create(), in_eid = 0;
    bool connected = false, warned = false, lsock_ready = false;
    uint64_t next_try = 0, connect_at = 0, last_switch = 0, last_sources = 0, last_fps = 0, last_stats = now_ms(),
             stat_pictures = 0, stat_bytes = 0;
    struct srt_stats_head prev = { 0 };
    LOG("srt: output %d: %s %s", o->n, u.listen ? "listening at" : "calling", src);
    status_set(o, "searching", "", "", "");
    share_set_lost(o, true); /* until the first picture */
    while (running && x && msg && x->r.dp.buf && x->t.abuf && x->abuf && eid >= 0) {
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
        if (x->splash_at && !x->got && now >= x->splash_at) {
            request_splash(o);
            x->splash_at = 0;
        }

        /* The connection: call the sender (again a second after a failure), or wait for it to call. */
        if (sock < 0 && lsock < 0 && now >= next_try) {
            if (u.listen) {
                struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)u.port) };
                lsock = srt_socket(&u);
                if (lsock >= 0 && !srt.bind(lsock, (struct sockaddr *)&a, sizeof a) && !srt.listen(lsock, 1)) {
                    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR;
                    srt.epoll_add_usock(eid, lsock, &ev);
                    in_eid++;
                    status_set(o, "searching", "", "", "");
                    warned = false;
                } else {
                    char st[96];
                    snprintf(st, sizeof st, "cannot receive on port %d", u.port);
                    if (!warned)
                        LOG("srt: output %d: %s: %s (trying again)", o->n, st, srt.getlasterror_str());
                    warned = true;
                    status_set(o, st, src, "", "");
                    if (lsock >= 0)
                        srt.close(lsock);
                    lsock = -1;
                    next_try = now + 2000;
                }
            } else {
                struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
                char port[8];
                snprintf(port, sizeof port, "%d", u.port);
                next_try = now + 1000;
                if (getaddrinfo(u.host, port, &hints, &ai) || !ai) {
                    char ip[64];
                    read_ip(ip, sizeof ip);
                    status_set(o, strcmp(ip, "no network") ? "cannot find the sender's address" : "waiting for network",
                               src, "", "");
                } else if ((sock = srt_socket(&u)) >= 0 && srt.connect(sock, ai->ai_addr, (int)ai->ai_addrlen) >= 0) {
                    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR;
                    srt.epoll_add_usock(eid, sock, &ev);
                    in_eid++;
                    connect_at = now;
                    char ip[INET_ADDRSTRLEN] = "";
                    inet_ntop(AF_INET, &((struct sockaddr_in *)ai->ai_addr)->sin_addr, ip, sizeof ip);
                    snprintf(x->from, sizeof x->from, "%s:%d", ip, u.port);
                    if (!x->got)
                        status_set(o, "connecting", src, x->from, "");
                } else if (sock >= 0) {
                    srt.close(sock);
                    sock = -1;
                }
                if (ai)
                    freeaddrinfo(ai);
            }
        }
        if (lsock >= 0 && lsock_ready) { /* a sender is calling (accept when there is none says so) */
            struct sockaddr_in a;
            int al = sizeof a;
            int c = srt.accept(lsock, (struct sockaddr *)&a, &al);
            if (c >= 0) {
                char ip[INET_ADDRSTRLEN] = "";
                inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
                if (!rtp_from_ok(o, &a)) {
                    LOG("srt: output %d: refused %s (not the source IP %s)", o->n, ip, o->source_ip);
                    srt.close(c);
                } else if (sock >= 0) {
                    LOG("srt: output %d: refused %s (already receiving from %s)", o->n, ip, x->from);
                    srt.close(c);
                } else {
                    sock = c;
                    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR;
                    srt.epoll_add_usock(eid, sock, &ev);
                    in_eid++;
                    connected = true;
                    snprintf(x->from, sizeof x->from, "%s:%d", ip, ntohs(a.sin_port));
                    LOG("srt: output %d: %s connected", o->n, x->from);
                    if (!x->got)
                        status_set(o, "connecting", src, x->from, "");
                    memset(&prev, 0, sizeof prev);
                }
            }
        }
        if (sock >= 0 && !connected) {
            int st = srt.getsockstate(sock);
            if (st == SRTS_CONNECTED) {
                connected = true;
                warned = false;
                memset(&prev, 0, sizeof prev);
                LOG("srt: output %d: connected to %s", o->n, x->from);
            } else if (st > SRTS_CONNECTED || now - connect_at > 5000) {
                char why[96];
                snprintf(why, sizeof why, "%s", srt_why(sock));
                if (!warned)
                    LOG("srt: output %d: cannot connect to %s: %s (trying again)", o->n, x->from, why);
                warned = true;
                srt.close(sock);
                sock = -1;
                in_eid--;
                if (offer) {
                    ret = -1;
                    break;
                }
                char state[160];
                snprintf(state, sizeof state, "cannot connect: %s", why);
                if (!x->got)
                    status_set(o, state, src, x->from, "");
            }
        }

        int rd[4], rn = 4, ready = 0;
        int wait = x->r.hw_on && x->r.hw.fed > x->r.hw.decoded ? 4 : 20;
        if (in_eid > 0)
            ready = srt.epoll_wait(eid, rd, &rn, NULL, NULL, wait, NULL, NULL, NULL, NULL);
        else
            usleep((useconds_t)wait * 1000);
        lsock_ready = false;
        for (int i = 0; ready > 0 && i < rn && i < 4; i++)
            lsock_ready |= lsock >= 0 && rd[i] == lsock;
        uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
        now = now_ms();

        for (int k = 0; k < 256 && connected; k++) { /* everything waiting, before decoding anything */
            int n = srt.recvmsg(sock, (char *)msg, 1500);
            if (n > 0) {
                stat_bytes += (uint64_t)n;
                srt_message(x, msg, (size_t)n, recv_us, now);
                continue;
            }
            /* Nothing waiting, else the connection is gone (a sender that is gone stops its keepalives:
             * broken after SRT's peer idle timeout, 5 s). */
            if (n < 0 && srt.getlasterror(NULL) / 1000 == 6)
                break;
            LOG("srt: output %d: %s disconnected", o->n, x->from);
            srt.close(sock);
            sock = -1;
            in_eid--;
            connected = false;
            if (offer) /* the sender went, or was full: NDI finds it again */
                ret = -1;
            ts_reset(&x->t);
            x->r.dp.resync = true;
            next_try = u.listen ? now : now + 1000;
            break;
        }
        if (ret)
            break;
        /* An offer that gives no picture within 6 s isn't kept waiting for: NDI does better. */
        if (offer && !x->got && now - x->start > 6000) {
            LOG("srt: output %d: no picture from %s in 6 s", o->n, *x->from ? x->from : src);
            ret = -1;
            break;
        }
        if (x->r.hw_on)
            hwdec_poll(o, &x->r.hw, 0);
        if (audio_on && x->got && o->au.last_frame + 3000 < now && now - x->start > 3000 && o->au.pcm) {
            audio_close(o);
            audio_info(o, "no audio in this stream");
        }
        if (connected && x->t.v.pid < 0 && x->t.video_type && !x->got) {
            char st[64];
            snprintf(st, sizeof st, "cannot decode %s here",
                     x->t.video_type == 0x24 ? "HEVC (H.265)" : x->t.video_type == 0x10 ? "MPEG-4 video" : "MPEG-2 video");
            status_set(o, st, src, x->from, "");
        }

        if (now - last_fps >= 2000) { /* the frame rate as received */
            if (last_fps)
                snprintf(x->vid, sizeof x->vid, "%dx%d %.2f fps", x->r.w, x->r.h,
                         x->fps_pictures * 1000.0 / (double)(now - last_fps));
            x->fps_pictures = 0;
            last_fps = now;
            pthread_mutex_lock(&share_mu);
            snprintf(o->share_url, sizeof o->share_url, "%s", x->from);
            snprintf(o->share_video, sizeof o->share_video, "%s", x->vid);
            pthread_mutex_unlock(&share_mu);
        }
        if (x->got && now - x->last_video > RTP_LOST_MS) {
            LOG("srt: output %d: lost %s", o->n, src);
            if (offer) {
                ret = -1;
                break;
            }
            share_set_lost(o, true);
            x->got = false;
            x->r.dp.resync = true;
            x->r.hw.need_key = true;
            request_splash(o);
            audio_close(o);
            if (audio_on)
                audio_info(o, "");
            status_set(o, "searching", "", "", "");
        }
        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            union { struct srt_stats_head h; uint8_t all[2048]; } st = { 0 };
            if (connected && srt.bstats(sock, &st, 0) >= 0) {
                LOG("srt: output %d: %.1f Mbit/s, %d packets lost, %d resent, %d too late, %llu TS gaps, "
                    "%llu pictures in %.0f s%s", o->n, stat_bytes * 8 / 1e3 / (double)(now - last_stats),
                    st.h.rcv_loss - prev.rcv_loss, st.h.retrans - prev.retrans, st.h.rcv_drop - prev.rcv_drop,
                    (unsigned long long)x->t.cc_errors, (unsigned long long)(x->pictures - stat_pictures),
                    (now - last_stats) / 1000.0,
                    (x->r.hw_on && x->r.hw.need_key) || x->r.dp.resync ? ", waiting for a keyframe" : "");
                prev = st.h;
            }
            x->t.cc_errors = 0;
            stat_bytes = 0;
            stat_pictures = x->pictures;
            last_stats = now;
        }
    }
    if (sock >= 0)
        srt.close(sock);
    if (lsock >= 0)
        srt.close(lsock);
    if (eid >= 0)
        srt.epoll_release(eid);
    if (x) {
        h264_rx_close(o, &x->r);
        adec_close(&x->aac);
        free(x->r.dp.buf);
        free(x->t.abuf);
        free(x->abuf);
    }
    audio_close(o);
    free(x);
    free(msg);
    return ret;
}

/* Display in standby with an SRT stream: is the sender there? One try (about a second): wakes the
 * display when it is. */
bool srt_probe(struct output *o)
{
    struct srt_url u;
    const char *err;
    if (!srt_parse(o->target, &u, &err) || !srt_load()) {
        usleep(500000);
        return false;
    }
    bool found = false;
    int s = srt_socket(&u), eid = srt.epoll_create(), c = -1;
    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR, rd[2], rn = 2;
    if (s >= 0 && eid >= 0) {
        if (u.listen) {
            struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)u.port) };
            if (!srt.bind(s, (struct sockaddr *)&a, sizeof a) && !srt.listen(s, 1)) {
                srt.epoll_add_usock(eid, s, &ev);
                struct sockaddr_in from;
                int fl = sizeof from;
                if (srt.epoll_wait(eid, rd, &rn, NULL, NULL, 1000, NULL, NULL, NULL, NULL) > 0 &&
                    (c = srt.accept(s, (struct sockaddr *)&from, &fl)) >= 0)
                    found = rtp_from_ok(o, &from);
            }
        } else {
            struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
            char port[8];
            snprintf(port, sizeof port, "%d", u.port);
            if (!getaddrinfo(u.host, port, &hints, &ai) && ai && srt.connect(s, ai->ai_addr, (int)ai->ai_addrlen) >= 0) {
                for (int i = 0; i < 20 && srt.getsockstate(s) < SRTS_CONNECTED; i++)
                    usleep(50000);
                found = srt.getsockstate(s) == SRTS_CONNECTED;
            }
            if (ai)
                freeaddrinfo(ai);
        }
    }
    if (c >= 0)
        srt.close(c);
    if (s >= 0)
        srt.close(s);
    if (eid >= 0)
        srt.epoll_release(eid);
    if (!found)
        usleep(500000);
    return found;
}
