/* Connecting to the stream discovery found, or following the output that already receives it. */
#include "rx.h"
#include "output.h"
#include "share.h"
#include "status.h"

/* Another output already receives it: show its frames instead of decoding it again (only one that
 * takes PiNDI offers the same way: else a low-delay output could be shown SRT through the other). */
static bool connect_follow(struct output *o, struct rx *r, uint64_t now, const NDIlib_source_t *pick, bool backup)
{
    struct output *L = share_claim(o, pick->p_ndi_name, pick->p_url_address ? pick->p_url_address : "", "",
                                   (int)r->bandwidth + (r->offer_ok ? 100 + r->transport : 0));
    if (!L)
        return false;
    LOG("ndi: output %d: %s is already received by output %d, showing it from there (decoded once)", o->n,
        pick->p_ndi_name, L->n);
    r->following = true;
    r->follow_lost = false;
    r->on_backup = backup;
    r->search_since = 0;
    r->splash_at = 0;
    r->last_match = now;
    return true;
}

void rx_connect(struct output *o, struct rx *r, uint64_t now, const NDIlib_source_t *pick, bool backup)
{
    if (connect_follow(o, r, now, pick, backup))
        return;
    NDIlib_recv_create_v3_t rc = {
        .source_to_connect_to = *pick,
        .color_format = r->color,
        /* SRT only: NDI just to find the sender and read its offer */
        .bandwidth = r->transport == TR_SRT ? NDIlib_recv_bandwidth_metadata_only : r->bandwidth,
        .allow_video_fields = false,
        .p_ndi_recv_name = r->recv_name,
    };
    snprintf(r->cur_src, sizeof r->cur_src, "%s", pick->p_ndi_name);
    snprintf(r->cur_url, sizeof r->cur_url, "%s", pick->p_url_address ? pick->p_url_address : "");
    forward_new(o, r->cur_src);
    r->recv = ndi->recv_create_v3(&rc);
    if (r->recv && r->hx_mode) { /* a new connection starts with the NDI library's decoding */
        hwdec_close(o, &r->hw);
        r->hx_mode = false;
    }
    if (r->recv) {
        LOG("ndi: output %d: connecting to %s (%s)%s", o->n, r->cur_src, r->cur_url,
            backup ? " - main stream unavailable, using the backup" : "");
        r->on_backup = backup;
        r->search_since = 0;
        r->primary_check = now;
        if (strcmp(r->cur_src, r->last_src))
            o->au.extra_ms = o->au.logged_rate = 0; /* another sender: start afresh */
        snprintf(r->last_src, sizeof r->last_src, "%s", r->cur_src);
        status_set(o, "connecting", r->cur_src, r->cur_url, "");
        r->recv_start = now;
        r->last_alive = now + 5000; /* grace period for the first connection */
        r->got_frame = false;
    } else {
        LOG("ndi: output %d: cannot create receiver for %s", o->n, r->cur_src);
        snprintf(r->failed_src, sizeof r->failed_src, "%s", r->cur_src);
        share_release(o);
    }
    r->last_match = now;
}
