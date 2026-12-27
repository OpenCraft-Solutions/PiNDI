/* An SRT stream received: its sound, pictures and messages. */
#include "srt_rx.h"
#include "adec.h"
#include "audio_out.h"
#include "audio_play.h"
#include "h264_rx.h"
#include "output.h"
#include "s302m.h"
#include "share.h"
#include "srt_url.h"
#include "status.h"
#include "ts_demux.h"

/* A PiNDI sender's PTS (its capture time: UTC, 90 kHz, modulo 2^33) as 100 ns UTC; INT64_MAX if the
 * clocks are more than a minute apart. */
static int64_t ts_utc(int64_t pts)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t now = (int64_t)ts.tv_sec * 10000000 + ts.tv_nsec / 100;
    int64_t d = (now * 9 / 1000 - pts) & 0x1ffffffffLL;
    if (d >= 1LL << 32)
        d -= 1LL << 33; /* a little ahead: the clocks differ */
    if (d < -90000 * 60 || d > 90000 * 60)
        return INT64_MAX;
    return now - d * 1000 / 9;
}

static void srt_audio(struct srt_rx *x)
{
    struct output *o = x->o;
    struct ts_demux *t = &x->t;
    int ch = 2, rate = 48000, frames = 0;
    if (t->audio_type == TA_S302M) {
        frames = s302m_decode(t->abuf, t->alen, x->abuf, SRT_ACAP, &ch);
    } else if (t->audio_type == TA_AAC && adec_open(&x->aac)) {
        frames = adec_decode(&x->aac, t->abuf, t->alen, x->abuf, SRT_ACAP, &ch, &rate);
    } else if (!x->audio_said && x->audio_on) {
        x->audio_said = true;
        LOG("srt: output %d: %s audio cannot be played here%s", o->n,
            t->audio_type == TA_AAC ? "AAC" : *t->audio_name ? t->audio_name : "this",
            t->audio_type == TA_AAC ? " (it needs libavcodec)" : "");
        audio_info(o, "%s audio: not supported", t->audio_type == TA_AAC ? "AAC" : t->audio_name);
    }
    if (frames <= 0)
        return;
    if (t->done_pts >= 0) {
        x->a_pts += x->a_known ? ((t->done_pts - x->a_last + (1LL << 32)) & 0x1ffffffffLL) - (1LL << 32) : 0;
        x->a_last = t->done_pts;
        x->a_known = true;
    }
    NDIlib_audio_frame_v3_t a = {
        .sample_rate = rate, .no_channels = ch, .no_samples = frames, .timestamp = x->a_pts * 1000 / 9,
        .FourCC = NDIlib_FourCC_audio_type_FLTP, .p_data = (uint8_t *)x->abuf,
        .channel_stride_in_bytes = (int)(SRT_ACAP * sizeof(float)),
    };
    if (x->audio_on)
        audio_play(o, &a);
    share_audio(o, &a);
}

/* One TS packet through the demuxer, and what it completes on to the decoder or the speakers. */
static void srt_ts(struct srt_rx *x, const uint8_t *p, uint64_t recv_us, uint64_t now)
{
    struct output *o = x->o;
    int res;
    while ((res = ts_packet(&x->t, &x->r.dp, p)) != TS_NONE) {
        if (res == TS_AUDIO || res == TS_AUDIO_AGAIN) {
            srt_audio(x); /* also without audio here: outputs following this one may play it */
        } else {
            x->last_video = now;
            int64_t sent = x->t.pindi && x->t.done_pts >= 0 ? ts_utc(x->t.done_pts) : INT64_MAX;
            bool shown;
            if (h264_picture(o, &x->r, "H.264 SRT", "srt", x->src, x->from, x->vid, sizeof x->vid, sent, recv_us,
                             &shown)) {
                x->pictures++;
                x->fps_pictures++;
                if (!x->got) {
                    LOG("srt: output %d: first picture after %llu ms%s%s", o->n,
                        (unsigned long long)(now - x->start), *x->t.service ? ", from " : "", x->t.service);
                    share_set_lost(o, false);
                }
                x->got = true;
                x->splash_at = 0;
                status_set(o, shown ? "playing" : "cannot display (format)", x->src, x->from, x->vid);
            } else {
                status_set(o, "cannot decode H.264 here", x->src, x->from, "");
            }
        }
        if (res == TS_VIDEO || res == TS_AUDIO)
            break;
    }
}

/* An SRT message: its TS packets (one cut between messages is put back together). */
void srt_message(struct srt_rx *x, const uint8_t *m, size_t n, uint64_t recv_us, uint64_t now)
{
    struct ts_demux *t = &x->t;
    size_t at = 0;
    if (t->part_n) {
        size_t k = 188 - t->part_n < n ? 188 - t->part_n : n;
        memcpy(t->part + t->part_n, m, k);
        t->part_n += k;
        at = k;
        if (t->part_n < 188)
            return;
        srt_ts(x, t->part, recv_us, now);
        t->part_n = 0;
    }
    while (at < n) {
        if (m[at] != 0x47) {
            at++; /* find the next packet */
        } else if (at + 188 <= n) {
            srt_ts(x, m + at, recv_us, now);
            at += 188;
        } else {
            memcpy(t->part, m + at, n - at);
            t->part_n = n - at;
            break;
        }
    }
}
