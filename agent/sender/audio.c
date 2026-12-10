/* An input's audio thread. */
#include "audio.h"
#include "audio_dev.h"
#include "input.h"
#include "local_feed.h"
#include "status.h"

#include <alsa/asoundlib.h>

/* Stereo frames s[0..r) resampled to d[0..n) (linear; n is r +- 1 for drift). */
static void audio_stretch(const int16_t *s, int r, int16_t *d, int n)
{
    for (int i = 0; i < n; i++) {
        double pos = (double)i * (r - 1) / (n - 1);
        int j = (int)pos, k = j + 1 < r ? j + 1 : j;
        double f = pos - j;
        for (int c = 0; c < 2; c++)
            d[i * 2 + c] = (int16_t)lrint(s[j * 2 + c] * (1 - f) + s[k * 2 + c] * f);
    }
}

void *audio_thread(void *arg)
{
    struct input *in = arg;
    int16_t *buf = malloc(AUDIO_PERIOD * 2 * sizeof(int16_t));
    int16_t stretched[(AUDIO_PERIOD + 1) * 2];
    static const int16_t silence[AUDIO_PERIOD * 2];
    /* Ahead of the video decoding: a busy CPU then delays a picture rather than losing audio. */
    struct sched_param sp = { .sched_priority = 10 };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp))
        LOG("input %d: audio runs without real-time priority", in->n);
    bool logged_none = false, i2s, i2s_idle = false; /* i2s_idle: the bridge's I2S clock stopped */
    while (running && buf) {
        int card = audio_card_for(in->device, &i2s);
        if (card == -2) {
            set_audio_status(in, "waiting for the device");
            for (int i = 0; i < 20 && running; i++)
                usleep(100000);
            continue;
        }
        if (card < 0) {
            if (!logged_none)
                LOG("input %d: %s, sending video only", in->n,
                    card == -3 ? "no I2S sound card (tc358743-audio overlay)" : "no USB audio on this device");
            logged_none = true;
            set_audio_status(in, card == -3 ? "none (no I2S sound card yet: restart the device)" :
                                 strstr(in->device, ".csi-video-") ?
                                 "none (HDMI audio over I2S is not set up for this camera connector)" :
                                 "none (the device has no audio input)");
            for (int i = 0; i < 50 && running; i++)
                usleep(100000);
            continue;
        }
        logged_none = false;
        char dev[32], *name = NULL;
        snprintf(dev, sizeof dev, "plughw:%d,0", card);
        snd_card_get_name(card, &name);
        snd_pcm_t *pcm = NULL;
        int err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_CAPTURE, 0);
        if (!err)
            err = audio_params(pcm);
        if (err) {
            LOG("input %d: cannot capture audio from %s: %s", in->n, dev, snd_strerror(err));
            char st[128];
            snprintf(st, sizeof st, "cannot capture: %s", snd_strerror(err));
            set_audio_status(in, st);
            if (pcm)
                snd_pcm_close(pcm);
            free(name);
            for (int i = 0; i < 50 && running; i++)
                usleep(100000);
            continue;
        }
        char src[64];
        snprintf(src, sizeof src, "%s", name ? name : dev);
        char st[256];
        if (!i2s_idle) { /* else said when its sound comes back */
            LOG("input %d: audio from %s (%s), 48 kHz stereo", in->n, name ? name : "?", dev);
            snprintf(st, sizeof st, "48 kHz stereo from %s", src);
            set_audio_status(in, st);
        }
        free(name);

        /* NDI's synthesized timecodes count samples, but the card's audio clock is not the Pi's: a
         * card running a little fast or slow, or audio lost to an overrun, leaves the audio drifting
         * from real time (and the video) until receivers drop it for a few seconds to resync. So the
         * samples sent are kept in step with the Pi's clock: a read stretched by one sample either
         * way for drift, silence for audio that was lost. */
        int warm = 0, xruns = 0, log_xruns = 0;
        uint64_t t_start = 0, t_stat = now_ms(), t_log = t_stat, sent = 0;
        int64_t adjusted = 0, log_lost = 0; /* samples added (+) or removed (-) for drift; filled with silence */
        double base = 0, drift = 0;
        uint64_t quiet = 0; /* frames of silence from the card in a row (logged from 500 ms) */
        int lv_peak = 0, lv_n = 0;
        double lv_sum = 0;
        while (running) {
            snd_pcm_sframes_t r = snd_pcm_readi(pcm, buf, AUDIO_PERIOD);
            if (r == -EPIPE || r == -ESTRPIPE || r == -EINTR) {
                if (r == -EPIPE) {
                    xruns++;
                    log_xruns++;
                }
                if (snd_pcm_recover(pcm, (int)r, 1) < 0)
                    break;
                continue;
            }
            if (r < 0 && i2s && r == -EIO) {
                /* ALSA gave up waiting: the bridge sends no I2S clock while its HDMI source sends no sound. */
                if (!i2s_idle)
                    LOG("input %d: audio: no sound from the HDMI bridge (no I2S clock)", in->n);
                i2s_idle = true;
                set_audio_status(in, "no sound from the HDMI source (no I2S clock from the bridge)");
                break;
            }
            if (r < 0) {
                LOG("input %d: audio read: %s", in->n, snd_strerror((int)r));
                break; /* device gone: look for it again */
            }
            if (i2s_idle) {
                LOG("input %d: audio: sound from the HDMI bridge again, 48 kHz stereo", in->n);
                i2s_idle = false;
            }
            /* The card itself going silent (its HDMI audio dropping) looks like a network dropout at the
             * receivers, so say when it happens (under -60 dBFS for half a second), and keep each second's
             * level in in<n>.levels to look back at. */
            for (snd_pcm_sframes_t i = 0; i < r; i++) {
                int a = abs(buf[i * 2]), b = abs(buf[i * 2 + 1]), m = a > b ? a : b;
                if (m > lv_peak)
                    lv_peak = m;
                lv_sum += (double)buf[i * 2] * buf[i * 2] + (double)buf[i * 2 + 1] * buf[i * 2 + 1];
                if (++lv_n == AUDIO_RATE) {
                    levels_append(in, lv_peak, sqrt(lv_sum / (2.0 * lv_n)));
                    lv_peak = lv_n = 0;
                    lv_sum = 0;
                }
                if (m <= 32) {
                    if (++quiet == AUDIO_RATE / 2)
                        LOG("input %d: audio: the card sends silence", in->n);
                } else {
                    if (quiet >= AUDIO_RATE / 2)
                        LOG("input %d: audio: sound again after %.2f s of silence from the card", in->n,
                            quiet / (double)AUDIO_RATE);
                    quiet = 0;
                }
            }
            uint64_t now = now_us();
            snd_pcm_sframes_t avail = snd_pcm_avail_update(pcm);
            if (avail < 0)
                avail = 0;
            /* Samples captured (this read and those still waiting) ahead of the Pi's clock. */
            double ahead = (double)(sent + (uint64_t)r + (uint64_t)avail) - base -
                           (double)(now - t_start) * AUDIO_RATE / 1e6;
            if (warm < 50) { /* the first second: let the capture settle, then start the clock */
                warm++;
                t_start = now;
                base = (double)(sent + (uint64_t)r + (uint64_t)avail);
                ahead = 0;
            }
            drift += (ahead - drift) * 0.01;
            const int16_t *out = buf;
            int n = (int)r;
            if (!in->audio_sync) {
                /* sent as the card delivers it */
            } else if (ahead < -AUDIO_RATE / 10) { /* over 100 ms lost (an overrun): silence in its place */
                int gap = (int)-ahead;
                log_lost += gap;
                while (gap > 0) {
                    int k = gap < AUDIO_PERIOD ? gap : AUDIO_PERIOD;
                    audio_out(in, silence, k);
                    sent += (uint64_t)k;
                    gap -= k;
                }
                drift = 0;
            } else if (ahead > AUDIO_RATE / 10) { /* card far faster than one sample per read can fix */
                base += ahead;
                drift = 0;
            } else if (n > 2 && (drift > AUDIO_RATE / 200 || drift < -AUDIO_RATE / 200)) { /* 5 ms */
                int m = drift > 0 ? n - 1 : n + 1;
                audio_stretch(buf, n, stretched, m);
                adjusted += m - n;
                out = stretched;
                n = m;
            }
            audio_out(in, out, n);
            sent += (uint64_t)n;

            uint64_t ms = now_ms();
            double secs = warm < 50 ? 0 : (now - t_start) / 1e6;
            double ppm = secs > 10 ? -(double)adjusted / (secs * AUDIO_RATE) * 1e6 : 0;
            int hz = i2s ? LOAD(in->hdmi_rate) : 0;
            if (ms - t_stat >= 2000) {
                if (hz > 0 && hz != AUDIO_RATE) /* the bridge's clock: it would play too fast or slow */
                    snprintf(st, sizeof st, "the HDMI source sends %d Hz audio: set it to 48 kHz", hz);
                else if (in->audio_sync)
                    snprintf(st, sizeof st, "48 kHz stereo from %s (clock %+d ppm, %d overrun%s)", src,
                             (int)lrint(ppm), xruns, xruns == 1 ? "" : "s");
                else
                    snprintf(st, sizeof st, "48 kHz stereo from %s (device timing, %d overrun%s)", src, xruns,
                             xruns == 1 ? "" : "s");
                set_audio_status(in, st);
                t_stat = ms;
            }
            if (ms - t_log >= 60000) {
                if (in->audio_sync)
                    LOG("input %d: audio: card clock %+.0f ppm, %d overrun%s, %.2f s of lost audio filled", in->n,
                        ppm, log_xruns, log_xruns == 1 ? "" : "s", log_lost / (double)AUDIO_RATE);
                else
                    LOG("input %d: audio: device timing, %d overrun%s", in->n, log_xruns, log_xruns == 1 ? "" : "s");
                log_xruns = 0;
                log_lost = 0;
                t_log = ms;
            }
        }
        snd_pcm_close(pcm);
        if (running) {
            if (!i2s_idle) {
                LOG("input %d: audio device lost", in->n);
                set_audio_status(in, "device lost, retrying");
            }
            usleep(1000000);
        }
    }
    free(buf);
    return NULL;
}
