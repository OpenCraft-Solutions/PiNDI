/* What a card's capture reports: its levels and silences, the status every 2 s, the log every minute. */
#include "audio_cap.h"
#include "input.h"
#include "local_feed.h"
#include "status.h"

/* The card itself going silent (its HDMI audio dropping) looks like a network dropout at the
 * receivers, so say when it happens (under -60 dBFS for half a second), and keep each second's
 * level in in<n>.levels to look back at. */
void audio_cap_levels(struct audio_cap *a, int r)
{
    const int16_t *buf = a->buf;
    for (int i = 0; i < r; i++) {
        int l = abs(buf[i * 2]), rt = abs(buf[i * 2 + 1]), m = l > rt ? l : rt;
        if (m > a->lv_peak)
            a->lv_peak = m;
        a->lv_sum += (double)buf[i * 2] * buf[i * 2] + (double)buf[i * 2 + 1] * buf[i * 2 + 1];
        if (++a->lv_n == AUDIO_RATE) {
            levels_append(a->in, a->lv_peak, sqrt(a->lv_sum / (2.0 * a->lv_n)));
            a->lv_peak = a->lv_n = 0;
            a->lv_sum = 0;
        }
        if (m <= 32) {
            if (++a->quiet == AUDIO_RATE / 2)
                LOG("input %d: audio: the card sends silence", a->in->n);
        } else {
            if (a->quiet >= AUDIO_RATE / 2)
                LOG("input %d: audio: sound again after %.2f s of silence from the card", a->in->n,
                    a->quiet / (double)AUDIO_RATE);
            a->quiet = 0;
        }
    }
}

/* now: when the last read was taken (us). */
void audio_cap_report(struct audio_cap *a, uint64_t now)
{
    struct input *in = a->in;
    uint64_t ms = now_ms();
    double secs = a->warm < 50 ? 0 : (now - a->t_start) / 1e6;
    double ppm = secs > 10 ? -(double)a->adjusted / (secs * AUDIO_RATE) * 1e6 : 0;
    int hz = a->i2s ? LOAD(in->hdmi_rate) : 0;
    if (ms - a->t_stat >= 2000) {
        if (hz > 0 && hz != AUDIO_RATE) /* the bridge's clock: it would play too fast or slow */
            snprintf(a->st, sizeof a->st, "the HDMI source sends %d Hz audio: set it to 48 kHz", hz);
        else if (in->audio_sync)
            snprintf(a->st, sizeof a->st, "48 kHz stereo from %s (clock %+d ppm, %d overrun%s)", a->src,
                     (int)lrint(ppm), a->xruns, a->xruns == 1 ? "" : "s");
        else
            snprintf(a->st, sizeof a->st, "48 kHz stereo from %s (device timing, %d overrun%s)", a->src, a->xruns,
                     a->xruns == 1 ? "" : "s");
        set_audio_status(in, a->st);
        a->t_stat = ms;
    }
    if (ms - a->t_log >= 60000) {
        if (in->audio_sync)
            LOG("input %d: audio: card clock %+.0f ppm, %d overrun%s, %.2f s of lost audio filled", in->n, ppm,
                a->log_xruns, a->log_xruns == 1 ? "" : "s", a->log_lost / (double)AUDIO_RATE);
        else
            LOG("input %d: audio: device timing, %d overrun%s", in->n, a->log_xruns, a->log_xruns == 1 ? "" : "s");
        a->log_xruns = 0;
        a->log_lost = 0;
        a->t_log = ms;
    }
}
