/* Sending H.264 and sound over SRT, in a transport stream. */
#include "srt_send.h"
#include "rtp_out.h"
#include "rtp_send.h"
#include "srt_peer.h"
#include "srt_url.h"
#include "ts_mux.h"

/* One encoded picture (Annex B), captured at t (100 ns UTC). */
void srt_send_video(struct srt_out *s, const uint8_t *data, size_t len, int64_t t, bool key)
{
    if (!srt_peers(s))
        return;
    if (key || now_ms() - s->psi_ms >= 500)
        ts_psi(s);
    /* An access unit delimiter first (H.222.0 asks for one in each access unit), unless it has one. */
    static const uint8_t aud[] = { 0, 0, 0, 1, 0x09, 0xf0 };
    size_t at = 0;
    const uint8_t *nal = NULL;
    size_t nlen = 0;
    bool has_aud = annexb_next(data, len, &at, &nal, &nlen) && nlen && (nal[0] & 0x1f) == 9;
    size_t need = len + (has_aud ? 0 : sizeof aud);
    if (s->pes_cap < need) {
        free(s->pes);
        s->pes_cap = need + 65536;
        if (!(s->pes = malloc(s->pes_cap))) {
            s->pes_cap = 0;
            return;
        }
    }
    size_t n = 0;
    if (!has_aud) {
        memcpy(s->pes, aud, sizeof aud);
        n = sizeof aud;
    }
    memcpy(s->pes + n, data, len);
    n += len;
    ts_pes(s, &s->vm, TS_PID_VIDEO, &s->cc_v, 0xe0, ts90(t), 0x10 | (key ? 0x40 : 0), ts90(now_100ns()) - TS_PCR_DELAY,
           s->pes, n);
}

static uint8_t rev8(uint8_t b)
{
    b = (uint8_t)((b & 0xf0) >> 4 | (b & 0x0f) << 4);
    b = (uint8_t)((b & 0xcc) >> 2 | (b & 0x33) << 2);
    return (uint8_t)((b & 0xaa) >> 1 | (b & 0x55) << 1);
}

/* n frames of 48 kHz stereo audio as SMPTE 302M: 4-byte header, then each frame as two 20-bit AES3
 * subframes (16-bit sample, then the V, U, C and F bits; F starts each 192-frame block), bit-reversed. */
void srt_send_audio(struct srt_out *s, const int16_t *smp, int n)
{
    if (!srt_peers(s))
        return;
    /* The first frame's capture time: they end about now. Kept on a frame count, so the PTS run evenly,
     * and taken again if that drifts from the clock by more than 40 ms. */
    int64_t now = now_100ns(), start = now - (int64_t)n * 10000000 / AUDIO_RATE;
    int64_t expect = s->a_base + (int64_t)(s->a_frames * 10000000 / AUDIO_RATE);
    if (!s->a_base || llabs(expect - start) > 400000) {
        s->a_base = start;
        s->a_frames = 0;
    }
    uint8_t buf[4 + TS_AUDIO_MAX * 5];
    for (int at = 0; at < n; at += TS_AUDIO_MAX) {
        int k = n - at < TS_AUDIO_MAX ? n - at : TS_AUDIO_MAX;
        put32(buf, (uint32_t)(k * 5) << 16); /* payload size; 2 channels, 16 bits */
        uint8_t *o = buf + 4;
        for (int i = 0; i < k; i++, o += 5) {
            uint16_t l = (uint16_t)smp[(at + i) * 2], r = (uint16_t)smp[(at + i) * 2 + 1];
            uint8_t f = (s->a_frames + (uint64_t)i) % 192 ? 0 : 0x10;
            o[0] = rev8((uint8_t)l);
            o[1] = rev8((uint8_t)(l >> 8));
            o[2] = (uint8_t)(rev8((uint8_t)((r & 0x0f) << 4)) | f);
            o[3] = rev8((uint8_t)(r >> 4));
            o[4] = rev8((uint8_t)(r >> 12));
        }
        int64_t t = s->a_base + (int64_t)(s->a_frames * 10000000 / AUDIO_RATE);
        ts_pes(s, &s->am, TS_PID_AUDIO, &s->cc_a, 0xbd, ts90(t), 0, 0, buf, 4 + (size_t)k * 5);
        s->a_frames += (uint64_t)k;
    }
}
