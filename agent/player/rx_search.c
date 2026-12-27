/* The receiver with no NDI connection: RTP and SRT streams, local inputs, and searching discovery. */
#include "rx.h"
#include "audio_out.h"
#include "frame.h"
#include "local_input.h"
#include "output.h"
#include "rtp.h"
#include "share.h"
#include "source_switch.h"
#include "srt.h"
#include "status.h"

/* H.264 over RTP or SRT, not NDI. */
void rx_play_stream(struct output *o, struct rx *r, bool rtp)
{
    /* Shared by outputs with the same stream (passphrase included) and source IP. */
    char shown[sizeof o->target];
    stream_shown(o->target, shown, sizeof shown);
    struct output *L = share_claim(o, o->target, "", o->source_ip, -1);
    if (L) {
        LOG("%s: output %d: %s is already received by output %d, showing it from there (decoded once)",
            rtp ? "rtp" : "srt", o->n, shown, L->n);
        r->following = true;
        r->follow_lost = false;
        r->on_backup = false;
        r->search_since = 0;
        r->splash_at = 0;
        return;
    }
    int sw = rtp ? rtp_play(o, &r->switch_seen, r->find, r->audio_on, r->stats_ms, r->splash_at)
                 : srt_play(o, &r->switch_seen, r->find, r->audio_on, r->stats_ms, r->splash_at, o->target, NULL,
                            false);
    share_release(o);
    uint64_t now = now_ms();
    if (r->audio_on)
        audio_info(o, "");
    r->splash_at = 0;
    rx_switched(o, r, sw, now);
}

/* One of this device's own capture inputs: straight from pindi-sender, not over NDI. */
static bool search_local(struct output *o, struct rx *r)
{
    char lpath[64];
    if (!local_find(o, lpath, sizeof lpath))
        return false;
    int sw = local_play(o, lpath, &r->switch_seen, r->find, r->audio_on, r->stats_ms);
    uint64_t now = now_ms();
    if (r->audio_on)
        audio_info(o, "");
    rx_switched(o, r, sw, now);
    return true;
}

/* The main stream, or after it has had 3 s to appear, the backup. */
static const NDIlib_source_t *search_pick(struct output *o, struct rx *r, uint64_t now, const NDIlib_source_t *srcs,
                                   uint32_t count, bool *backup)
{
    /* The move history only counts for the stream it is about (the target may have changed since). */
    bool same = *r->left_url && now - r->left_at <= 120000 && name_matches(r->left_src, o->target, o->alt);
    const NDIlib_source_t *p = find_primary(o, srcs, count, r->failed_src, same ? r->left_url : "");
    *backup = false;
    if (!p && *o->backup && now - r->search_since >= 3000) {
        for (uint32_t i = 0; i < count && !p; i++)
            if (srcs[i].p_ndi_name && name_matches(srcs[i].p_ndi_name, o->backup, "") &&
                strcmp(srcs[i].p_ndi_name, r->failed_src))
                p = &srcs[i];
        *backup = p != NULL;
    }
    return p;
}

static void search_log(struct rx *r, struct output *o, const NDIlib_source_t *srcs, uint32_t count)
{
    if (count != r->last_count && sources_owner(o)) {
        LOG("ndi: %u source(s) visible", count);
        for (uint32_t i = 0; i < count && i < 20; i++)
            LOG("ndi:   %s", srcs[i].p_ndi_name);
        if (count > 20)
            LOG("ndi:   ... and %u more", count - 20);
    }
    r->last_count = count;
}

void rx_search(struct output *o, struct rx *r, uint64_t now)
{
    if (search_local(o, r))
        return;
    if (!r->search_since)
        r->search_since = now;
    /* With a backup, the last picture stays up while it takes over (at most 6 s). */
    if (r->splash_at && now >= r->splash_at) {
        request_splash(o);
        r->splash_at = 0;
    }
    status_set(o, "searching", "", "", "");
    ndi->find_wait_for_sources(r->find, 250);
    uint32_t count = 0;
    const NDIlib_source_t *srcs = ndi->find_get_current_sources(r->find, &count);
    sources_publish(srcs, count);
    search_log(r, o, srcs, count);
    bool backup;
    const NDIlib_source_t *p = search_pick(o, r, now, srcs, count, &backup);
    if (p) {
        rx_connect(o, r, now, p, backup);
    } else if (now - r->last_match > 30000 && now - r->find_created > 30000) {
        /* Nothing for a while: restart discovery in case the network changed. */
        LOG("ndi: output %d: no match for 30 s, restarting discovery", o->n);
        ndi->find_destroy(r->find);
        r->find = NULL;
    }
}
