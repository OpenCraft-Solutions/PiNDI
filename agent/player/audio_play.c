/* Playing received sound, kept in step with the picture. */
#include "audio_play.h"
#include "audio_out.h"
#include "output.h"

#include <alsa/asoundlib.h>

/* Play an NDI audio frame (planar float, any channel count) as 16 bit stereo. */
void audio_play(struct output *o, const NDIlib_audio_frame_v3_t *a)
{
    uint64_t tnow = now_ms();
    if (o->au.last_frame && tnow - o->au.last_frame > o->au.max_gap && tnow - o->au.last_frame < 5000)
        o->au.max_gap = tnow - o->au.last_frame;
    /* A long wait for audio: say whether the sender sent late too (its timestamps have the same gap)
     * or sent on time and the audio was held up on the way (network, NDI). */
    if (o->au.last_frame && tnow - o->au.last_frame > 150 && tnow - o->au.last_frame < 60000 && o->au.last_sent)
        LOG("audio: output %d: no audio for %llu ms; the sender sent it %.0f ms apart", o->n,
            (unsigned long long)(tnow - o->au.last_frame), (double)(a->timestamp - o->au.last_sent) / 1e4);
    o->au.last_sent = a->timestamp;
    o->au.last_frame = tnow;
    o->au.frames++;
    o->au.in += a->no_samples > 0 ? a->no_samples : 0;
    if (a->FourCC != NDIlib_FourCC_audio_type_FLTP || a->no_samples <= 0 || a->no_channels <= 0 ||
        a->sample_rate <= 0)
        return;
    const char *where = !strcasecmp(o->audio_s, "analog") ? "headphone jack" : "HDMI";
    if (o->au.pcm && o->au.rate != a->sample_rate)
        audio_close(o);
    if (!o->au.pcm && (now_ms() < o->au.retry_at || !audio_open(o, a->sample_rate)))
        return;
    audio_info(o, "%g kHz, %d channel%s%s → %s, %d ms delay%s", a->sample_rate / 1000.0, a->no_channels,
               a->no_channels == 1 ? "" : "s", a->no_channels > 2 ? " (first 2 played)" : "", where,
               o->audio_delay_ms + o->au.extra_ms, o->au.extra_ms ? " (raised: the audio arrives unevenly)" : "");

    size_t n = (size_t)a->no_samples;
    if (o->au.cap < n * 2) {
        free(o->au.buf);
        o->au.cap = n * 2;
        o->au.buf = malloc(o->au.cap * sizeof(int16_t));
        if (!o->au.buf) {
            o->au.cap = 0;
            return;
        }
    }
    const float *l = (const float *)a->p_data;
    const float *r = a->no_channels > 1 ? (const float *)(a->p_data + a->channel_stride_in_bytes) : l;
    for (size_t i = 0; i < n; i++) {
        float lv = l[i] * 32767.0f, rv = r[i] * 32767.0f;
        o->au.buf[i * 2] = (int16_t)(lv > 32767.0f ? 32767 : lv < -32768.0f ? -32768 : lv);
        o->au.buf[i * 2 + 1] = (int16_t)(rv > 32767.0f ? 32767 : rv < -32768.0f ? -32768 : rv);
    }
    if (__atomic_load_n(&o->hold, __ATOMIC_RELAXED)) /* the remote's Blank or Splash: silence, timing kept */
        memset(o->au.buf, 0, n * 2 * sizeof(int16_t));

    /* Keep the queue just before a write near the target: if it has grown beyond target + slack
     * (sender clock faster than ours), drop the oldest part of this frame. An underrun restarts
     * with the target delay of silence. */
    const int16_t *p = o->au.buf;
    snd_pcm_sframes_t avail = snd_pcm_avail_update(o->au.pcm);
    snd_pcm_uframes_t buffer, period;
    if (avail == -EPIPE || avail == -ESTRPIPE) {
        o->au.xruns++;
        audio_grow(o);
        snd_pcm_prepare(o->au.pcm);
        audio_prefill(o);
        avail = snd_pcm_avail_update(o->au.pcm);
    }
    if (avail < 0 || snd_pcm_get_params(o->au.pcm, &buffer, &period)) {
        LOG("audio: output %d: device error (%s), reopening", o->n, snd_strerror((int)avail));
        audio_close(o);
        return;
    }
    snd_pcm_uframes_t queued = buffer > (snd_pcm_uframes_t)avail ? buffer - avail : 0;
    /* Senders deliver audio in bursts; only a queue that stays above target + slack for a whole
     * 2 s window means their clock runs faster than ours. Then trim the excess. */
    if (!o->au.win_start || queued < o->au.win_min)
        o->au.win_min = queued;
    if (!o->au.win_start)
        o->au.win_start = tnow;
    if (tnow - o->au.win_start >= 2000) {
        if (o->au.win_min > o->au.target + o->au.slack)
            o->au.pending_drop = o->au.win_min - o->au.target;
        o->au.win_start = tnow;
        o->au.win_min = queued;
    }
    if (o->au.pending_drop) {
        size_t drop = o->au.pending_drop;
        if (drop > n)
            drop = n;
        o->au.pending_drop -= drop;
        p += drop * 2;
        n -= drop;
        o->au.dropped += drop;
    }
    while (n > 0) {
        snd_pcm_sframes_t w = snd_pcm_writei(o->au.pcm, p, n);
        if (w == -EAGAIN) {
            o->au.dropped += n; /* full: drop the rest */
            break;
        }
        if (w < 0) {
            if (w == -EPIPE) {
                o->au.xruns++;
                audio_grow(o);
            }
            if (snd_pcm_recover(o->au.pcm, (int)w, 1) < 0) {
                LOG("audio: output %d: %s, reopening", o->n, snd_strerror((int)w));
                audio_close(o);
                return;
            }
            audio_prefill(o);
            continue;
        }
        p += w * 2;
        n -= (size_t)w;
    }
}
