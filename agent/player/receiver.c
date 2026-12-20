/* An output's receiver thread: finding its stream and showing it. Its steps are in rx_*.c, its state in rx.h. */
#include "receiver.h"
#include "output.h"
#include "rtp_net.h"
#include "rx.h"
#include "share.h"
#include "status.h"

/* One pass of the loop for a display that is in use, with an NDI stream or still without a stream. */
static void receive_once(struct output *o, struct rx *r, uint64_t now, bool rtp, bool srt_)
{
    rx_live_switch(o, r, now);
    rx_ip_check(o, r, now);
    if (rx_ensure_finder(o, r, now) || rx_watch_sources(o, r, now))
        return;
    if (!r->recv && (rtp || srt_)) {
        rx_play_stream(o, r, rtp);
        return;
    }
    if (!r->recv) {
        rx_search(o, r, now);
        return;
    }
    if (rx_backup_return(o, r, now))
        return;
    bool hx_leave;
    NDIlib_frame_type_e t = rx_capture(o, r, &now, &hx_leave);
    if (rx_offer(o, r, now) || rx_hx(o, r, now, hx_leave))
        return;
    int conns = rx_health(o, r, now);
    rx_stats(o, r, now, conns);
    rx_lost(o, r, now, t);
}

void *receiver(void *arg)
{
    struct output *o = arg;
    if (o->disabled) {
        status_set(o, "disabled", "", "", "");
        return NULL;
    }
    struct rx r;
    rx_init(o, &r);
    while (running) {
        uint64_t now = now_ms();
        if (!r.recv && r.hx_mode) {
            hwdec_close(o, &r.hw);
            r.hx_mode = false;
        }
        if (!r.recv && *o->share_src)
            share_release(o); /* our receiver is gone: the outputs following it search on their own */
        if (r.following) {
            rx_follow(o, &r, now);
            continue;
        }
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        bool standby = !usable && o->standby; /* display in standby */
        pthread_mutex_unlock(&o->lock);
        if (standby)
            rx_standby_switch(o, &r, now);
        uint32_t rtp_group;
        int rtp_port;
        bool rtp = rtp_url(o->target, &rtp_group, &rtp_port), srt_ = !strncasecmp(o->target, "srt://", 6);
        if ((!standby || !rtp) && r.rtp_probe >= 0) {
            close(r.rtp_probe);
            r.rtp_probe = -1;
        }
        if (standby)
            rx_standby(o, &r, now, rtp, srt_, rtp_group, rtp_port);
        else if (!usable)
            rx_no_monitor(o, &r, now);
        else
            receive_once(o, &r, now, rtp, srt_);
    }
    rx_cleanup(o, &r);
    return NULL;
}
