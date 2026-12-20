/* Sending a card's audio in step with the Pi's clock (audio_cap.h): stretched by a sample for drift, silence for
 * audio lost to an overrun. */
#include "audio_cap.h"
#include "input.h"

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

/* Samples lost (gap): silence in their place. */
static void audio_fill(struct audio_cap *a, int gap)
{
    static const int16_t silence[AUDIO_PERIOD * 2];
    a->log_lost += gap;
    while (gap > 0) {
        int k = gap < AUDIO_PERIOD ? gap : AUDIO_PERIOD;
        audio_out(a->in, silence, k);
        a->sent += (uint64_t)k;
        gap -= k;
    }
}

/* The r frames just read, sent. Returns the time (us) they were taken at. */
uint64_t audio_cap_send(struct audio_cap *a, int r)
{
    uint64_t now = now_us();
    snd_pcm_sframes_t avail = snd_pcm_avail_update(a->pcm);
    if (avail < 0)
        avail = 0;
    /* Samples captured (this read and those still waiting) ahead of the Pi's clock. */
    double ahead = (double)(a->sent + (uint64_t)r + (uint64_t)avail) - a->base -
                   (double)(now - a->t_start) * AUDIO_RATE / 1e6;
    if (a->warm < 50) { /* the first second: let the capture settle, then start the clock */
        a->warm++;
        a->t_start = now;
        a->base = (double)(a->sent + (uint64_t)r + (uint64_t)avail);
        ahead = 0;
    }
    a->drift += (ahead - a->drift) * 0.01;
    const int16_t *out = a->buf;
    int n = r;
    if (!a->in->audio_sync) {
        /* sent as the card delivers it */
    } else if (ahead < -AUDIO_RATE / 10) { /* over 100 ms lost (an overrun): silence in its place */
        audio_fill(a, (int)-ahead);
        a->drift = 0;
    } else if (ahead > AUDIO_RATE / 10) { /* card far faster than one sample per read can fix */
        a->base += ahead;
        a->drift = 0;
    } else if (n > 2 && (a->drift > AUDIO_RATE / 200 || a->drift < -AUDIO_RATE / 200)) { /* 5 ms */
        int m = a->drift > 0 ? n - 1 : n + 1;
        audio_stretch(a->buf, n, a->stretched, m);
        a->adjusted += m - n;
        out = a->stretched;
        n = m;
    }
    audio_out(a->in, out, n);
    a->sent += (uint64_t)n;
    return now;
}
