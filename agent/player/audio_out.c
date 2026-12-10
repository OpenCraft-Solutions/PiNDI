/* ALSA sound output: opening and sizing a device. */
#include "audio_out.h"
#include "device.h"
#include "output.h"

#include <alsa/asoundlib.h>

/* ------------------------------------------------------------------ audio (receiver thread) */

void audio_info(struct output *o, const char *fmt, ...)
{
    char buf[sizeof o->au.info], path[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!strcmp(buf, o->au.info))
        return;
    snprintf(o->au.info, sizeof o->au.info, "%s", buf);
    snprintf(path, sizeof path, RUN_DIR "/out%d.audio", o->n);
    char line[sizeof buf + 2];
    snprintf(line, sizeof line, "%s\n", buf);
    write_file_atomic(path, line);
}

void audio_close(struct output *o)
{
    if (o->au.pcm) {
        snd_pcm_drop(o->au.pcm);
        snd_pcm_close(o->au.pcm);
        o->au.pcm = NULL;
    }
    o->au.rate = 0;
    o->au.win_start = 0;
    o->au.pending_drop = 0;
}

/* ALSA device for this output: its own HDMI port (Pi 4/5: vc4hdmi0/1, Pi 3: vc4hdmi), or the jack. */
static void audio_device(struct output *o, char *dev, size_t n)
{
    if (!strcasecmp(o->audio_s, "analog")) {
        snprintf(dev, n, "plughw:CARD=Headphones,DEV=0");
        return;
    }
    int port = 0;
    sscanf(o->conn_name, "HDMI-A-%d", &port);
    char card[32];
    snprintf(card, sizeof card, "vc4hdmi%d", port > 0 ? port - 1 : 0);
    if (snd_card_get_index(card) < 0)
        snprintf(card, sizeof card, "vc4hdmi");
    /* "hdmi:" wraps the IEC958 framing the vc4 HDMI audio needs. */
    snprintf(dev, n, "hdmi:CARD=%s,DEV=0", card);
}

/* After opening or an underrun: queue the target delay as silence, so frames that arrive
 * with some jitter (or in large chunks) find audio still playing. */
void audio_prefill(struct output *o)
{
    static const int16_t zero[2 * 480] = { 0 };
    snd_pcm_uframes_t left = o->au.target;
    while (left > 0) {
        snd_pcm_sframes_t w = snd_pcm_writei(o->au.pcm, zero, left < 480 ? left : 480);
        if (w <= 0)
            break;
        left -= (snd_pcm_uframes_t)w;
    }
}

bool audio_open(struct output *o, int rate)
{
    char dev[64];
    audio_device(o, dev, sizeof dev);
    const char *where = !strcasecmp(o->audio_s, "analog") ? "headphone jack" : "HDMI";
    snd_pcm_t *pcm = NULL;
    snd_pcm_uframes_t buffer = 0, period = 0;
    int target_ms = o->audio_delay_ms;
    int err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
    if (!err)
        /* Room for the target, the slack and a large NDI audio frame (some senders use 100 ms). */
        err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, rate, 1,
                                 (unsigned)(target_ms + 300) * 1000);
    if (!err)
        err = snd_pcm_get_params(pcm, &buffer, &period);
    if (!err) {
        /* Keep the level just before each write between target and target + slack (see audio_play). */
        snd_pcm_sw_params_t *sw;
        snd_pcm_sw_params_alloca(&sw);
        o->au.target = (snd_pcm_uframes_t)rate * (target_ms + o->au.extra_ms) / 1000;
        o->au.slack = (snd_pcm_uframes_t)rate * 25 / 1000;
        if (o->au.target + o->au.slack > buffer)
            o->au.target = buffer > o->au.slack ? buffer - o->au.slack : buffer / 2;
        err = snd_pcm_sw_params_current(pcm, sw);
        if (!err)
            err = snd_pcm_sw_params_set_start_threshold(pcm, sw, o->au.target);
        if (!err)
            err = snd_pcm_sw_params(pcm, sw);
    }
    if (err) {
        if (pcm)
            snd_pcm_close(pcm);
        LOG("audio: output %d: cannot play on %s (%s): %s", o->n, where, dev, snd_strerror(err));
        audio_info(o, "cannot play on the %s: %s", where, snd_strerror(err));
        o->au.retry_at = now_ms() + 10000;
        return false;
    }
    o->au.pcm = pcm;
    o->au.rate = rate;
    audio_prefill(o);
    if (rate != o->au.logged_rate) /* senders that pause their audio reopen often: log once */
        LOG("audio: output %d: %d Hz on %s (%s), %d ms delay", o->n, rate, where, dev, target_ms + o->au.extra_ms);
    o->au.logged_rate = rate;
    return true;
}

/* An underrun: the sender's audio arrives with more jitter than the delay covers. Add 20 ms
 * (up to 300 ms extra) for this source; the web UI shows the delay actually used. */
void audio_grow(struct output *o)
{
    if (o->au.extra_ms >= 300)
        return;
    o->au.extra_ms += 20;
    snd_pcm_uframes_t add = (snd_pcm_uframes_t)o->au.rate * 20 / 1000, buffer, period;
    if (!snd_pcm_get_params(o->au.pcm, &buffer, &period) && o->au.target + add + o->au.slack <= buffer)
        o->au.target += add;
    LOG("audio: output %d: underrun, delay now %d ms", o->n, o->audio_delay_ms + o->au.extra_ms);
}
