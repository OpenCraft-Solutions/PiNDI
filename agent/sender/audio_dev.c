/* ALSA capture devices: finding and opening them; audio levels. */
#include "audio_dev.h"
#include "capture_mode.h"
#include "hwenc.h"
#include "input.h"
#include "local_feed.h"
#include "rtp_out.h"
#include "rtp_send.h"
#include "srt_peer.h"
#include "srt_send.h"

/* ------------------------------------------------------------------ audio thread */

/* The ALSA card of the video device: the one on the same USB device, or for a camera connector's receiver the
 * HDMI bridge's I2S sound card ("tc358743", from the tc358743-audio overlay) when PINDI_CSI_AUDIO names that
 * connector. -1 if it has none, -2 if the device is gone, -3 for the I2S connector without its sound card. */
int audio_card_for(const char *video_dev, bool *i2s)
{
    char real[PATH_MAX], sys[PATH_MAX + 64], usb[PATH_MAX];
    *i2s = false;
    if (!realpath(video_dev, real) || strncmp(real, "/dev/", 5))
        return -2;
    snprintf(sys, sizeof sys, "/sys/class/video4linux/%s/device", real + 5);
    if (!realpath(sys, usb))
        return -1;
    if (!strstr(usb, "/usb")) {
        /* A sound card next to it would be some other device. A receiver is <address>.csi; CAM0 is CSI-2 0 (Pi 5:
         * 1f00110000, Pi 3/4: 3f800000 / fe800000), as csi_connector in pindi-web.py. */
        const char *base = strrchr(usb, '/') + 1, *want = getenv("PINDI_CSI_AUDIO");
        size_t n = strlen(base);
        if (!want || n < 4 || strcmp(base + n - 4, ".csi"))
            return -1;
        bool cam0 = !strncmp(base, "1f00110000.", 11) || !strncmp(base, "3f800000.", 9) ||
                    !strncmp(base, "fe800000.", 9);
        if (strcasecmp(want, cam0 ? "CAM0" : "CAM1"))
            return -1;
        *i2s = true;
        int card = snd_card_get_index("tc358743");
        return card >= 0 ? card : -3;
    }
    char *slash = strrchr(usb, '/'); /* .../1-1.4/1-1.4:1.0 -> .../1-1.4 (the USB device) */
    if (!slash)
        return -1;
    *slash = 0;
    for (int card = 0; card < 32; card++) {
        char p[64], dev[PATH_MAX];
        snprintf(p, sizeof p, "/sys/class/sound/card%d/device", card);
        if (!realpath(p, dev))
            continue;
        size_t n = strlen(usb);
        if (!strncmp(dev, usb, n) && dev[n] == '/')
            return card;
    }
    return -1;
}

/* 48 kHz stereo, 20 ms periods, 500 ms buffer. Set explicitly: with snd_pcm_set_params()'s choice
 * (25 ms periods) the MS2109 capture cards fail every read with an I/O error. The long buffer rides
 * out the thread being held off by video decoding instead of overrunning (lost audio). */
int audio_params(snd_pcm_t *pcm)
{
    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    unsigned rate = AUDIO_RATE;
    snd_pcm_uframes_t period = AUDIO_PERIOD, buffer = AUDIO_PERIOD * 25;
    int err = snd_pcm_hw_params_any(pcm, hw);
    if (!err)
        err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (!err)
        err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
    if (!err)
        err = snd_pcm_hw_params_set_channels(pcm, hw, 2);
    if (!err)
        err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL);
    if (!err)
        err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL);
    if (!err)
        err = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);
    if (!err)
        err = snd_pcm_hw_params(pcm, hw);
    return err;
}

/* One line per second of audio: wall-clock time, peak and RMS in dBFS. Kept to about 10000 lines. */
void levels_append(struct input *in, int peak, double rms)
{
    char path[64];
    snprintf(path, sizeof path, RUN_DIR "/in%d.levels", in->n);
    struct stat sb;
    if (!stat(path, &sb) && sb.st_size > 512 * 1024) {
        char old[72];
        snprintf(old, sizeof old, "%s.old", path);
        rename(path, old);
    }
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    fprintf(f, "%02d:%02d:%02d.%03ld peak %6.1f rms %6.1f\n", tm.tm_hour, tm.tm_min, tm.tm_sec,
            ts.tv_nsec / 1000000, peak ? 20 * log10(peak / 32768.0) : -99.0,
            rms > 0 ? 20 * log10(rms / 32768.0) : -99.0);
    fclose(f);
}

/* Hand n frames to this device's own display and to NDI (or RTP, SRT). */
void audio_out(struct input *in, const int16_t *s, int n)
{
    struct local_feed *lf = in->lf;
    if (local_wanted(lf)) { /* this device's own display */
        uint64_t wr = lf->audio_wr;
        for (int i = 0; i < n; i++) {
            size_t at = (size_t)((wr + (uint64_t)i) % LOCAL_AUDIO) * 2;
            lf->audio[at] = s[i * 2];
            lf->audio[at + 1] = s[i * 2 + 1];
        }
        STORE(lf->audio_wr, wr + (uint64_t)n);
    }
    if (in->rtp) {
        if (in->r.fd >= 0)
            rtp_send_audio(&in->r, s, n);
        return;
    }
    if (in->srt) {
        if (in->s.thr_on && *enc_dev)
            srt_send_audio(&in->s, s, n);
        return;
    }
    if (in->offer && in->s.thr_on) /* PiNDI decoders taking it over SRT (nothing is sent to none) */
        srt_send_audio(&in->s, s, n);
    /* Nobody listening: drop, as for the video. */
    if (!ndi->send_get_no_connections(in->send, 0))
        return;
    NDIlib_audio_frame_interleaved_16s_t a = {
        .sample_rate = AUDIO_RATE, .no_channels = 2, .no_samples = n,
        .timecode = NDIlib_send_timecode_synthesize, .reference_level = 0, .p_data = (int16_t *)s,
    };
    uint64_t t = now_us();
    ndi->util_send_send_audio_interleaved_16s(in->send, &a);
    t = now_us() - t;
    if (t > 50000)
        LOG("input %d: audio: NDI took %llu ms to take 20 ms of audio", in->n, (unsigned long long)t / 1000);
}
