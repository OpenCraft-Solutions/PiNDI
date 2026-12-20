/* An input's audio thread. A card's capture is in audio_cap.h and its steps (audio_card.c, audio_clock.c,
 * audio_report.c). */
#include "audio.h"
#include "audio_cap.h"
#include "input.h"
#include "status.h"

/* Read until the card goes (or the HDMI bridge's I2S clock stops: *i2s_idle). */
static void audio_capture(struct audio_cap *a, bool *i2s_idle)
{
    struct input *in = a->in;
    a->t_stat = a->t_log = now_ms();
    while (running) {
        snd_pcm_sframes_t r = snd_pcm_readi(a->pcm, a->buf, AUDIO_PERIOD);
        if (r == -EPIPE || r == -ESTRPIPE || r == -EINTR) {
            if (r == -EPIPE) {
                a->xruns++;
                a->log_xruns++;
            }
            if (snd_pcm_recover(a->pcm, (int)r, 1) < 0)
                break;
            continue;
        }
        if (r < 0 && a->i2s && r == -EIO) {
            /* ALSA gave up waiting: the bridge sends no I2S clock while its HDMI source sends no sound. */
            if (!*i2s_idle)
                LOG("input %d: audio: no sound from the HDMI bridge (no I2S clock)", in->n);
            *i2s_idle = true;
            set_audio_status(in, "no sound from the HDMI source (no I2S clock from the bridge)");
            break;
        }
        if (r < 0) {
            LOG("input %d: audio read: %s", in->n, snd_strerror((int)r));
            break; /* device gone: look for it again */
        }
        if (*i2s_idle) {
            LOG("input %d: audio: sound from the HDMI bridge again, 48 kHz stereo", in->n);
            *i2s_idle = false;
        }
        audio_cap_levels(a, (int)r);
        audio_cap_report(a, audio_cap_send(a, (int)r));
    }
}

void *audio_thread(void *arg)
{
    struct input *in = arg;
    int16_t *buf = malloc(AUDIO_PERIOD * 2 * sizeof(int16_t));
    /* Ahead of the video decoding: a busy CPU then delays a picture rather than losing audio. */
    struct sched_param sp = { .sched_priority = 10 };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp))
        LOG("input %d: audio runs without real-time priority", in->n);
    bool logged_none = false, i2s_idle = false; /* i2s_idle: the bridge's I2S clock stopped */
    while (running && buf) {
        struct audio_cap a = { .in = in, .buf = buf };
        if (!audio_cap_open(&a, &logged_none, i2s_idle))
            continue;
        audio_capture(&a, &i2s_idle);
        snd_pcm_close(a.pcm);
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
