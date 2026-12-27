/* RTP packets: whose they are, sender reports and L16 sound (rtp_play.c plays the stream). */
#include "rtp.h"
#include "audio_play.h"
#include "h264_rx.h"
#include "output.h"
#include "rtp_net.h"
#include "share.h"

/* Is the packet from the output's source IP (if it has one)? */
bool rtp_from_ok(struct output *o, const struct sockaddr_in *from)
{
    struct in_addr want;
    return !*o->source_ip || inet_pton(AF_INET, o->source_ip, &want) != 1 || want.s_addr == from->sin_addr.s_addr;
}

/* RTCP: the video sender's report ties its timestamps to its wall clock. */
void rtp_rtcp(struct h264_rx *r, const uint8_t *p, size_t n)
{
    while (n >= 4 && (p[0] >> 6) == 2) {
        size_t len = ((size_t)p[2] << 8 | p[3]) * 4 + 4;
        if (len > n)
            return;
        if (p[1] == 200 && len >= 28 && (!r->dp.seq_known || get32(p + 4) == r->dp.ssrc)) {
            uint64_t secs = get32(p + 8), frac = get32(p + 12);
            if (secs > 2208988800u) {
                r->sr_ntp = (int64_t)(secs - 2208988800u) * 10000000 + (int64_t)((frac * 10000000) >> 32);
                r->sr_rtp = get32(p + 16);
                r->sr_ssrc = get32(p + 4);
            }
        }
        p += len;
        n -= len;
    }
}

/* A picture's capture time (100 ns UTC) from the last sender report, else INT64_MAX. */
int64_t rtp_sent(const struct h264_rx *r, uint32_t ts)
{
    if (!r->sr_ntp || r->sr_ssrc != r->dp.ssrc)
        return INT64_MAX;
    return r->sr_ntp + (int64_t)(int32_t)(ts - r->sr_rtp) * 10000000 / 90000;
}

/* Audio packets waiting on afd, played as one frame. */
/* (Received whether or not this output plays it, play: outputs following it may.) */
void rtp_audio(struct output *o, struct h264_rx *r, float *abuf, size_t cap, bool play)
{
    uint8_t pkt[2048];
    size_t got = 0;
    int rate = 48000, ch = 2;
    for (int k = 0; k < 64; k++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(r->afd, pkt, sizeof pkt, 0, (struct sockaddr *)&from, &fl);
        size_t off, len;
        if (n < 0)
            break;
        if (!rtp_from_ok(o, &from) || !rtp_header(pkt, (size_t)n, &off, &len))
            continue;
        int pt = pkt[1] & 0x7f;
        int prate = pt == 10 || pt == 11 ? 44100 : 48000, pch = pt == 11 ? 1 : 2;
        uint32_t ts = get32(pkt + 4);
        r->audio_ts += r->audio_known ? (uint64_t)(int64_t)(int32_t)(ts - r->audio_last) : 0;
        r->audio_last = ts;
        r->audio_known = true;
        if (got && (prate != rate || pch != ch))
            break; /* the format changed: play what we have (the rest waits for the next call) */
        rate = prate;
        ch = pch;
        size_t frames = len / (2 * (size_t)ch);
        if (frames > cap - got)
            frames = cap - got;
        for (size_t i = 0; i < frames; i++)
            for (int c = 0; c < ch; c++) {
                const uint8_t *s = pkt + off + (i * (size_t)ch + (size_t)c) * 2;
                abuf[(size_t)c * cap + got + i] = (int16_t)(s[0] << 8 | s[1]) / 32768.0f;
            }
        got += frames;
        if (got == cap)
            break;
    }
    if (!got)
        return;
    NDIlib_audio_frame_v3_t a = {
        .sample_rate = rate, .no_channels = ch, .no_samples = (int)got,
        .timestamp = (int64_t)(r->audio_ts * 10000000 / (uint64_t)rate),
        .FourCC = NDIlib_FourCC_audio_type_FLTP, .p_data = (uint8_t *)abuf,
        .channel_stride_in_bytes = (int)(cap * sizeof(float)),
    };
    if (play)
        audio_play(o, &a);
    share_audio(o, &a);
}
