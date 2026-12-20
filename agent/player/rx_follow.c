/* Following another output's receiver: its frames and audio come to this output by themselves. */
#include "rx.h"
#include "device.h"
#include "frame.h"
#include "output.h"
#include "share.h"
#include "source_switch.h"
#include "status.h"

/* The leader checks the codec: show its answer here too. */
static void follow_copy_codec(struct output *o, struct rx *r, int lead_n, uint64_t now)
{
    if (now - r->codec_copy_at < 1000)
        return;
    r->codec_copy_at = now;
    char path[64], buf[512] = "";
    snprintf(path, sizeof path, RUN_DIR "/out%d.codec", lead_n);
    FILE *f = fopen(path, "r");
    if (f) {
        buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
        fclose(f);
    }
    if (*buf && strcmp(buf, r->codec_copied)) {
        snprintf(path, sizeof path, RUN_DIR "/out%d.codec", o->n);
        write_file_atomic(path, buf);
        snprintf(r->codec_copied, sizeof r->codec_copied, "%s", buf);
    }
}

/* Stop following: the leader stopped (!led), or this output switched to another stream (sw). */
static void follow_stop(struct output *o, struct rx *r, uint64_t now, bool led, int sw)
{
    share_leave(o);
    r->following = false;
    r->codec_copied[0] = 0;
    rx_audio_reset(o, r);
    r->search_since = now;
    r->failed_src[0] = 0;
    if (!led) {
        LOG("ndi: output %d: the receiver it showed stopped", o->n);
        if (*o->backup) {
            r->splash_at = now + 6000; /* hold the picture while the other stream takes over */
            if (!r->on_backup)
                r->search_since = now - 3000;
        } else {
            request_splash(o);
        }
    } else if (sw) {
        r->splash_at = now + 6000; /* keep the picture until the new stream's first frame */
        if (sw == 2)
            rx_new_finder(o, r);
    }
    r->on_backup = false;
    status_set(o, "searching", "", "", "");
}

/* Stops when the leader stops receiving, this display goes away or this output gets another stream. */
void rx_follow(struct output *o, struct rx *r, uint64_t now)
{
    char src[256] = "", url[128] = "", vid[64] = "", lead_src[256] = "";
    int lead_n = 0;
    bool lost = false;
    pthread_mutex_lock(&share_mu);
    struct output *L = o->leader;
    if (L) {
        lead_n = L->n;
        snprintf(lead_src, sizeof lead_src, "%s", L->share_src);
        snprintf(url, sizeof url, "%s", L->share_url);
        snprintf(vid, sizeof vid, "%s", L->share_video);
        lost = L->share_lost;
    }
    pthread_mutex_unlock(&share_mu);
    stream_shown(lead_src, src, sizeof src); /* an SRT stream's passphrase isn't shown */
    pthread_mutex_lock(&o->lock);
    bool use = o->usable;
    pthread_mutex_unlock(&o->lock);
    int sw = 0;
    if (L && use && now - r->switch_check >= 300) {
        r->switch_check = now;
        sw = switch_poll(o, &r->switch_seen);
    }
    if (!L || !use || sw) {
        follow_stop(o, r, now, L != NULL, sw);
        return;
    }
    /* An RTP or SRT leader waits on when its stream stops: the splash here too until it is back. */
    if (lost && !r->follow_lost)
        request_splash(o);
    r->follow_lost = lost;
    if (lost)
        status_set(o, "searching", "", "", "");
    else
        status_set(o, r->on_backup ? "playing (backup)" : "playing", src, url, vid);
    follow_copy_codec(o, r, lead_n, now);
    usleep(50000);
}
