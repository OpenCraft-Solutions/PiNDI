/* An input's sound card: found (the one that belongs to its video device) and opened for capture. */
#include "audio_cap.h"
#include "input.h"
#include "status.h"

static void audio_wait(int tenths)
{
    for (int i = 0; i < tenths && running; i++)
        usleep(100000);
}

/* False: none yet (the status says why), after waiting a while before the next try. */
bool audio_cap_open(struct audio_cap *a, bool *logged_none, bool i2s_idle)
{
    struct input *in = a->in;
    int card = audio_card_for(in->device, &a->i2s);
    if (card == -2) {
        set_audio_status(in, "waiting for the device");
        audio_wait(20);
        return false;
    }
    if (card < 0) {
        if (!*logged_none)
            LOG("input %d: %s, sending video only", in->n,
                card == -3 ? "no I2S sound card (tc358743-audio overlay)" : "no USB audio on this device");
        *logged_none = true;
        set_audio_status(in, card == -3 ? "none (no I2S sound card yet: restart the device)" :
                             strstr(in->device, ".csi-video-") ?
                             "none (HDMI audio over I2S is not set up for this camera connector)" :
                             "none (the device has no audio input)");
        audio_wait(50);
        return false;
    }
    *logged_none = false;
    char dev[32], *name = NULL;
    snprintf(dev, sizeof dev, "plughw:%d,0", card);
    snd_card_get_name(card, &name);
    int err = snd_pcm_open(&a->pcm, dev, SND_PCM_STREAM_CAPTURE, 0);
    if (!err)
        err = audio_params(a->pcm);
    if (err) {
        LOG("input %d: cannot capture audio from %s: %s", in->n, dev, snd_strerror(err));
        char st[128];
        snprintf(st, sizeof st, "cannot capture: %s", snd_strerror(err));
        set_audio_status(in, st);
        if (a->pcm)
            snd_pcm_close(a->pcm);
        free(name);
        audio_wait(50);
        return false;
    }
    snprintf(a->src, sizeof a->src, "%s", name ? name : dev);
    if (!i2s_idle) { /* else said when its sound comes back */
        LOG("input %d: audio from %s (%s), 48 kHz stereo", in->n, name ? name : "?", dev);
        snprintf(a->st, sizeof a->st, "48 kHz stereo from %s", a->src);
        set_audio_status(in, a->st);
    }
    free(name);
    return true;
}
