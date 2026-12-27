/* The receiver's state from start to end, and small steps its other parts share. */
#include "rx.h"
#include "audio_out.h"
#include "device.h"
#include "frame.h"
#include "output.h"
#include "share.h"
#include "status.h"

void rx_init(struct output *o, struct rx *r)
{
    *r = (struct rx){ .last_count = UINT32_MAX, .hw = { .fd = -1 }, .prev_conns = -1, .rtp_probe = -1 };
    const char *bw_s = ocfg(o->n, "BANDWIDTH", cfg("PINDI_BANDWIDTH", "highest"));
    r->bandwidth = !strcasecmp(bw_s, "lowest") ? NDIlib_recv_bandwidth_lowest : NDIlib_recv_bandwidth_highest;
    r->frame_timeout = atoi(cfg("PINDI_FRAME_TIMEOUT_MS", "0"));
    r->stats_ms = atoi(cfg("PINDI_STATS_SEC", "60")) * 1000;
    r->extra = cfg("PINDI_EXTRA_IPS", "");
    rx_set_extra_ips(o, r);
    snprintf(r->recv_name, sizeof r->recv_name, nout > 1 ? "PiNDI %s output %d" : "PiNDI %s", serial, o->n);
    r->color = (o->has_uyvy || o->has_nv16) ? NDIlib_recv_color_format_UYVY_BGRA : NDIlib_recv_color_format_BGRX_BGRA;
    r->audio_on = strcasecmp(o->audio_s, "off") != 0;
    audio_info(o, r->audio_on ? "" : "off");
    const char *tr_s = ocfg(o->n, "VIA", cfg("PINDI_VIA", "auto"));
    r->transport = o->low_delay ? TR_NDI /* SRT's resend buffer and H.264 cost frames */
                   : !strcasecmp(tr_s, "ndi") ? TR_NDI : !strcasecmp(tr_s, "srt") ? TR_SRT : TR_AUTO;
    /* SRT where the sender offers it: always when asked for, else with the hardware decoder (NDI's SpeedHQ is
     * the better picture where both are decoded in software). */
    r->offer_ok = r->transport == TR_SRT || (r->transport == TR_AUTO && *hw_dev && o->has_nv12 && !o->sw);
}

void rx_cleanup(struct output *o, struct rx *r)
{
    share_release(o);
    share_leave(o);
    hwdec_close(o, &r->hw);
    if (r->probe.on)
        pthread_join(r->probe.thr, NULL);
    if (r->rtp_probe >= 0)
        close(r->rtp_probe);
    if (r->recv)
        rx_recv_close(o, r);
    audio_close(o);
    if (r->find)
        ndi->find_destroy(r->find);
}

void rx_set_extra_ips(struct output *o, struct rx *r)
{
    snprintf(r->extra_ips, sizeof r->extra_ips, "%s%s%s", r->extra, *o->source_ip && *r->extra ? "," : "",
             o->source_ip);
}

/* The source IP changed (a switch returned 2): discovery starts again, asking the new one. */
void rx_new_finder(struct output *o, struct rx *r)
{
    if (!r->find)
        return;
    rx_set_extra_ips(o, r);
    ndi->find_destroy(r->find);
    r->find = NULL;
}

void rx_make_finder(struct rx *r, uint64_t now)
{
    NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                .p_extra_ips = *r->extra_ips ? r->extra_ips : NULL };
    r->find = ndi->find_create_v2(&fc);
    r->find_created = r->last_match = now;
}

/* Every receiver of the output's ends here: the remote's buttons go back over it (forward.c). */
void rx_recv_close(struct output *o, struct rx *r)
{
    forward_none(o);
    ndi->recv_destroy(r->recv);
    r->recv = NULL;
}

void rx_disconnect(struct output *o, struct rx *r)
{
    rx_recv_close(o, r);
    audio_close(o);
}

void rx_audio_reset(struct output *o, struct rx *r)
{
    audio_close(o);
    if (r->audio_on)
        audio_info(o, "");
}

/* Our stream is there while the display sleeps: ask for it to be woken. */
void rx_wake(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    o->wake_request = true;
    pthread_mutex_unlock(&o->lock);
    wake();
}

/* After an RTP, SRT or local stream returned sw: a switch searches for the new stream, else the splash. */
void rx_switched(struct output *o, struct rx *r, int sw, uint64_t now)
{
    if (sw) {
        r->splash_at = now + 6000; /* keep the picture until the new stream's first frame */
        r->search_since = now;
        r->failed_src[0] = 0;
        status_set(o, "searching", "", "", "");
        if (sw == 2)
            rx_new_finder(o, r);
    } else {
        request_splash(o);
    }
}
