/* Sending H.264 and L16 sound over RTP. */
#include "rtp_send.h"
#include "rtp_out.h"
#include "rtp_packet.h"

/* One NAL unit (no start code): as it is if it fits a packet, else in FU-A fragments. */
static void rtp_send_nal(struct rtp_out *r, const uint8_t *nal, size_t len, uint32_t ts, bool last)
{
    if (len <= RTP_PAYLOAD) {
        rtp_packet(r, &r->v, 0, RTP_PT_VIDEO, last, ts, nal, len, NULL, 0);
        return;
    }
    uint8_t fu[2] = { (uint8_t)((nal[0] & 0xe0) | 28), (uint8_t)(0x80 | (nal[0] & 0x1f)) }; /* FU indicator, start */
    size_t at = 1; /* the NAL header travels in the FU header */
    while (at < len) {
        size_t n = len - at < RTP_PAYLOAD - 2 ? len - at : RTP_PAYLOAD - 2;
        bool end = at + n == len;
        if (end)
            fu[1] |= 0x40;
        rtp_packet(r, &r->v, 0, RTP_PT_VIDEO, last && end, ts, fu, 2, nal + at, n);
        fu[1] &= 0x1f; /* neither start nor end */
        at += n;
    }
}

/* Next NAL unit in Annex B data from *at: its start (after the start code) and length; false at the end. */
bool annexb_next(const uint8_t *d, size_t len, size_t *at, const uint8_t **nal, size_t *nlen)
{
    size_t i = *at;
    while (i + 3 <= len && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1))
        i++;
    if (i + 3 > len)
        return false;
    size_t s = i + 3, e = s;
    while (e + 3 <= len && !(d[e] == 0 && d[e + 1] == 0 && d[e + 2] == 1))
        e++;
    if (e + 3 > len)
        e = len;
    *at = e;
    while (e > s && d[e - 1] == 0) /* a 4-byte start code's first zero, or trailing zeros */
        e--;
    *nal = d + s;
    *nlen = e - s;
    return true;
}

/* One encoded picture (Annex B), captured at t (100 ns UTC). */
void rtp_send_video(struct rtp_out *r, const uint8_t *data, size_t len, int64_t t)
{
    uint32_t ts = r->v.ts_base + (uint32_t)(t * 9 / 1000); /* 90 kHz */
    const uint8_t *nal = NULL, *next = NULL;
    size_t at = 0, nlen = 0, nnext = 0;
    bool has = annexb_next(data, len, &at, &nal, &nlen);
    while (has) {
        bool more;
        do /* the next non-empty unit: is this one the picture's last? */
            more = annexb_next(data, len, &at, &next, &nnext);
        while (more && !nnext);
        if (nlen) {
            int type = nal[0] & 0x1f;
            bool changed = false;
            if (type == 7 && nlen <= sizeof r->sps && (nlen != r->sps_len || memcmp(r->sps, nal, nlen))) {
                memcpy(r->sps, nal, nlen);
                r->sps_len = nlen;
                changed = true;
            } else if (type == 8 && nlen <= sizeof r->pps && (nlen != r->pps_len || memcmp(r->pps, nal, nlen))) {
                memcpy(r->pps, nal, nlen);
                r->pps_len = nlen;
                changed = true;
            }
            if (changed && r->sps_len >= 4 && r->pps_len)
                rtp_write_sdp(r);
            if (type != 9) /* access unit delimiters are optional; the marker bit ends a picture */
                rtp_send_nal(r, nal, nlen, ts, !more);
        }
        nal = next;
        nlen = nnext;
        has = more;
    }
    if (now_ms() - r->v.sr_ms >= 1000) {
        int64_t now = now_100ns();
        rtcp_sr(r, &r->v, 1, now, r->v.ts_base + (uint32_t)(now * 9 / 1000));
    }
}

/* n frames of 48 kHz stereo audio, sent as they are captured. */
void rtp_send_audio(struct rtp_out *r, const int16_t *s, int n)
{
    uint8_t be[RTP_AUDIO_FRAMES * 4];
    for (int at = 0; at < n; at += RTP_AUDIO_FRAMES) {
        int k = n - at < RTP_AUDIO_FRAMES ? n - at : RTP_AUDIO_FRAMES;
        for (int i = 0; i < k * 2; i++) { /* network byte order */
            uint16_t v = (uint16_t)s[at * 2 + i];
            be[i * 2] = (uint8_t)(v >> 8);
            be[i * 2 + 1] = (uint8_t)v;
        }
        uint32_t ts = r->a.ts_base + (uint32_t)r->samples;
        rtp_packet(r, &r->a, 2, RTP_PT_AUDIO, false, ts, be, (size_t)k * 4, NULL, 0);
        r->samples += (uint64_t)k;
    }
    r->a.last_ts = r->a.ts_base + (uint32_t)r->samples;
    r->a.last_100ns = now_100ns();
    if (now_ms() - r->a.sr_ms >= 1000) /* the samples just sent end about now */
        rtcp_sr(r, &r->a, 3, r->a.last_100ns, r->a.last_ts);
}
