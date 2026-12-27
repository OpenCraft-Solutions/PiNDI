/* The capture loop's reports: the status every 2 s, the log every minute. */
#include "cap.h"
#include "deflicker.h"
#include "hwenc.h"
#include "input.h"
#include "local_feed.h"
#include "ndi_send.h"
#include "srt.h"
#include "status.h"
#include "tally.h"

/* Deflicker's status: how much it evens out. */
static void cap_deflicker_status(struct cap *s, float df_peak, int df_frames)
{
    char d[64];
    if (!df_frames)
        snprintf(d, sizeof d, "deflicker on");
    else if (df_peak < 0.02f)
        snprintf(d, sizeof d, "deflicker on (steady picture)");
    else
        snprintf(d, sizeof d, "deflicker evening out up to %.0f%%", df_peak * 100);
    set_picture_status(s->in, d);
}

/* The status line: what is sent where, and to whom. */
static void cap_status_line(struct cap *s, char *st, size_t n, double secs, int sent, int alt_sent)
{
    struct input *in = s->in;
    bool local = s->local;
    if (s->why) {
        snprintf(st, n, "%s%s", s->why, local ? " (shown on this device)" : "");
    } else if (s->pl.rtp) {
        snprintf(st, n, "sending H.264 RTP to %s (%.0f fps)%s", in->rtp_dest, sent / secs,
                 local ? ", also shown on this device" : "");
    } else if (s->pl.srt) {
        char ss[128];
        srt_status(&in->s, ss, sizeof ss, sent / secs);
        snprintf(st, n, "%s%s", ss, local ? ", also shown on this device" : "");
    } else if (in->hx && ndi_eval_over) {
        snprintf(st, n, "NDI|HX video stopped: 30-minute limit of the NDI Advanced SDK evaluation (sound goes on)");
    } else if (s->conns) {
        snprintf(st, n, "sending (%d receiver%s, %.0f fps over NDI)%s", s->conns, s->conns == 1 ? "" : "s",
                 sent / secs, local ? ", also shown on this device" : "");
    } else if (s->offered) {
        st[0] = 0; /* the offer's line below says it all */
    } else if (local) {
        snprintf(st, n, "shown on this device (no NDI receivers)");
    } else {
        snprintf(st, n, "ready (no receivers)");
    }
    if (s->offered && !s->why) {
        size_t k = strlen(st);
        snprintf(st + k, n - k, "%ssending H.264 over SRT to %d PiNDI decoder%s (%.0f fps)%s", k ? "; " : "",
                 s->offered, s->offered == 1 ? "" : "s", alt_sent / secs,
                 !k && local ? ", also shown on this device" : "");
    }
    s->tally = LOAD(in->tally); /* a switcher (vMix, TriCaster...) has it on program/preview */
    size_t k = strlen(st);
    snprintf(st + k, n - k, "%s",
             s->tally == TALLY_PROGRAM ? " - ON AIR" : s->tally == TALLY_PREVIEW ? " - on preview" : "");
}

void cap_status(struct cap *s, uint64_t now)
{
    struct pipeline *pl = &s->pl;
    pthread_mutex_lock(&pl->mu);
    int frames = pl->frames, damaged = pl->damaged, sent = pl->ndi_sent, alt_sent = pl->alt_sent;
    pl->frames = pl->damaged = pl->ndi_sent = pl->alt_sent = 0;
    float df_peak = 0;
    int df_frames = 0;
    if (pl->df) {
        df_peak = pl->df->peak;
        df_frames = pl->df->frames;
        pl->df->peak = 0;
        pl->df->frames = 0;
    }
    pthread_mutex_unlock(&pl->mu);
    if (pl->df)
        cap_deflicker_status(s, df_peak, df_frames);
    double secs = (now - s->t0) / 1000.0;
    char st[200];
    cap_status_line(s, st, sizeof st, secs, sent, alt_sent);
    status(s->in, st, s->mode_desc, frames / secs, s->cam / secs, damaged);
    if (s->csi.sd >= 0) /* for the audio thread's status */
        STORE(s->in->hdmi_rate, csi_audio_rate(&s->csi));
    s->log_cam += s->cam;
    s->log_sent += frames;
    s->log_ndi += sent;
    s->log_damaged += damaged;
    s->cam = 0;
    s->t0 = now;
}

/* SRT messages dropped since the last call (a receiver's send buffer was full). */
static uint64_t cap_srt_dropped(struct input *in)
{
    pthread_mutex_lock(&in->s.mu);
    uint64_t dropped = in->s.dropped;
    in->s.dropped = 0;
    pthread_mutex_unlock(&in->s.mu);
    return dropped;
}

void cap_log(struct cap *s, uint64_t now)
{
    struct input *in = s->in;
    struct pipeline *pl = &s->pl;
    double secs = (now - s->t_log) / 1000.0;
    LOG("input %d: last %.0f s: camera %.1f fps, decoded %.1f fps, %s %.1f fps, %d damaged frame%s skipped", in->n,
        secs, s->log_cam / secs, s->log_sent / secs, pl->rtp ? "RTP" : pl->srt ? "SRT" : "NDI", s->log_ndi / secs,
        s->log_damaged, s->log_damaged == 1 ? "" : "s");
    if (pl->rtp) {
        LOG("input %d: H.264 RTP: %d keyframes", in->n, pl->enc.keys);
        pl->enc.keys = 0;
    } else if (pl->srt) {
        uint64_t dropped = cap_srt_dropped(in);
        LOG("input %d: H.264 SRT: %d keyframes, %d forced for new receivers, %llu messages dropped "
            "(a receiver's send buffer was full)", in->n, pl->enc.keys, pl->enc.forced, (unsigned long long)dropped);
        pl->enc.keys = pl->enc.forced = 0;
    } else if (pl->hx) {
        LOG("input %d: NDI|HX: %d keyframes, %d forced for new receivers", in->n, pl->enc.keys, pl->enc.forced);
        pl->enc.keys = pl->enc.forced = 0;
    }
    if (in->offer && s->offered) {
        uint64_t dropped = cap_srt_dropped(in);
        LOG("input %d: H.264 over SRT to %d PiNDI decoder%s, %llu messages dropped", in->n, s->offered,
            s->offered == 1 ? "" : "s", (unsigned long long)dropped);
    }
    s->log_cam = s->log_sent = s->log_ndi = s->log_damaged = 0;
    s->t_log = now;
}
