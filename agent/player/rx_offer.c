/* A PiNDI sender's offer of H.264 over SRT: checked on the side (NDI goes on meanwhile), then taken while it
 * works. */
#include "rx.h"
#include "audio_out.h"
#include "frame.h"
#include "output.h"
#include "share.h"
#include "srt.h"
#include "status.h"

/* The probe found it works: play it until it stops or the stream is switched. */
static void offer_take(struct output *o, struct rx *r, uint64_t now)
{
    LOG("ndi: output %d: taking %s as H.264 over SRT from %s", o->n, r->cur_src, r->offer_url);
    r->offer_warned = false;
    ndi->recv_destroy(r->recv);
    r->recv = NULL;
    if (r->hx_mode) {
        hwdec_close(o, &r->hw);
        r->hx_mode = false;
    }
    audio_close(o);
    char shown[300];
    snprintf(shown, sizeof shown, "%s (H.264 over SRT)", r->cur_src);
    uint64_t began = now;
    int sw = srt_play(o, &r->switch_seen, r->find, r->audio_on, r->stats_ms, now + 6000, r->offer_url, shown, true);
    share_release(o);
    now = now_ms();
    if (r->audio_on)
        audio_info(o, "");
    r->splash_at = now + 6000; /* keep the picture until the next stream's first frame */
    r->search_since = now;
    if (sw > 0) {
        r->failed_src[0] = 0;
        status_set(o, "searching", "", "", "");
        if (sw == 2)
            rx_new_finder(o, r);
    } else if (sw < 0) {
        /* One that played a while had a good run (the sender restarted...); one that failed at once will
         * likely fail again: wait longer each time, so the picture isn't broken off over and over. */
        r->offer_fails = now - began > 60000 ? 0 : r->offer_fails < 4 ? r->offer_fails + 1 : 4;
        uint64_t delay = (r->transport == TR_SRT ? 3000ULL : 60000ULL) << (r->offer_fails ? r->offer_fails - 1 : 0);
        LOG("ndi: output %d: H.264 over SRT from %s stopped: %s in %llu s", o->n, r->cur_src,
            r->transport == TR_SRT ? "trying again" : "back to NDI, trying SRT again",
            (unsigned long long)(delay / 1000));
        r->offer_retry_at = now + delay;
    } else {
        request_splash(o);
        r->splash_at = 0;
    }
}

/* True: the offer was taken and has ended (the NDI connection is gone), start over. */
bool rx_offer(struct output *o, struct rx *r, uint64_t now)
{
    int pr = offer_probe_reap(&r->probe);
    bool offered = r->offer_ok && !r->on_backup && *r->offer_url && !strcmp(r->offer_src, r->cur_src);
    if (offered && pr < 0 && !strcmp(r->probe.url, r->offer_url)) {
        if (!r->offer_warned)
            LOG("ndi: output %d: H.264 over SRT from %s is not available (its places are taken, or it can't "
                "be reached)%s", o->n, r->cur_src, r->transport == TR_SRT ? "" : ": staying on NDI");
        r->offer_warned = true;
        r->offer_retry_at = now + (r->transport == TR_SRT ? 3000 : 60000);
        if (r->transport == TR_SRT)
            status_set(o, "waiting: H.264 over SRT from this source is not available (all its places taken?)",
                       r->cur_src, r->cur_url, "");
    } else if (offered && pr > 0 && !strcmp(r->probe.url, r->offer_url)) {
        offer_take(o, r, now);
        return true;
    } else if (offered && !r->probe.on && now >= r->offer_retry_at) {
        snprintf(r->probe.url, sizeof r->probe.url, "%s", r->offer_url);
        r->probe.result = 0;
        r->probe.on = !pthread_create(&r->probe.thr, NULL, offer_probe_thread, &r->probe);
        if (!r->probe.on)
            r->offer_retry_at = now + 5000;
    }
    if (r->transport == TR_SRT && !offered && now - r->recv_start > 5000 && now - r->offer_said > 2000) {
        status_set(o, "waiting: no H.264 over SRT from this source (Transport is SRT only)", r->cur_src, r->cur_url,
                   "");
        r->offer_said = now;
    }
    return false;
}
