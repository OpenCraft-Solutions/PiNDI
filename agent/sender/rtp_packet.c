/* RTP packets, RTCP sender reports and the SDP file. */
#include "rtp_packet.h"
#include "device.h"
#include "rtp_out.h"

/* One RTP packet: 12-byte header, then up to two pieces of payload. */
void rtp_packet(struct rtp_out *r, struct rtp_stream *s, int port_add, int pt, bool marker, uint32_t ts,
                       const void *p1, size_t n1, const void *p2, size_t n2)
{
    uint8_t h[12];
    h[0] = 0x80; /* version 2 */
    h[1] = (uint8_t)(pt | (marker ? 0x80 : 0));
    h[2] = (uint8_t)(s->seq >> 8);
    h[3] = (uint8_t)s->seq;
    put32(h + 4, ts);
    put32(h + 8, s->ssrc);
    struct iovec iov[3] = { { h, sizeof h }, { (void *)p1, n1 }, { (void *)p2, n2 } };
    rtp_sendv(r, port_add, iov, n2 ? 3 : 2);
    s->seq++;
    s->packets++;
    s->octets += (uint32_t)(n1 + n2);
}

/* RTCP sender report (RFC 3550): this stream's timestamp at wall-clock time t. */
void rtcp_sr(struct rtp_out *r, struct rtp_stream *s, int port_add, int64_t t, uint32_t ts)
{
    uint8_t p[28];
    uint64_t secs = (uint64_t)(t / 10000000) + 2208988800u; /* NTP counts from 1900 */
    uint32_t frac = (uint32_t)(((uint64_t)(t % 10000000) << 32) / 10000000);
    p[0] = 0x80;
    p[1] = 200; /* SR */
    p[2] = 0;
    p[3] = 6; /* length in 32-bit words, minus one */
    put32(p + 4, s->ssrc);
    put32(p + 8, (uint32_t)secs);
    put32(p + 12, frac);
    put32(p + 16, ts);
    put32(p + 20, s->packets);
    put32(p + 24, s->octets);
    struct iovec iov = { p, sizeof p };
    rtp_sendv(r, port_add, &iov, 1);
    s->sr_ms = now_ms();
}

static size_t b64(const uint8_t *s, size_t n, char *d)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)s[i] << 16 | (i + 1 < n ? (uint32_t)s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
        d[o++] = t[v >> 18 & 63];
        d[o++] = t[v >> 12 & 63];
        d[o++] = i + 1 < n ? t[v >> 6 & 63] : '=';
        d[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    d[o] = 0;
    return o;
}

/* The session description for RTP receivers (VLC, ffmpeg, OBS...): written when the parameter sets
 * are first seen or change (another capture mode). */
void rtp_write_sdp(struct rtp_out *r)
{
    char src[INET_ADDRSTRLEN] = "0.0.0.0", dst[INET_ADDRSTRLEN], sps[180], pps[100], buf[1536];
    int t = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0); /* this device's address towards the receiver */
    struct sockaddr_in me;
    socklen_t ml = sizeof me;
    if (t >= 0 && !connect(t, (struct sockaddr *)&r->dst, sizeof r->dst) &&
        !getsockname(t, (struct sockaddr *)&me, &ml))
        inet_ntop(AF_INET, &me.sin_addr, src, sizeof src);
    if (t >= 0)
        close(t);
    inet_ntop(AF_INET, &r->dst.sin_addr, dst, sizeof dst);
    b64(r->sps, r->sps_len, sps);
    b64(r->pps, r->pps_len, pps);
    int port = ntohs(r->dst.sin_port), len;
    len = snprintf(buf, sizeof buf,
                   "v=0\r\no=- %u 1 IN IP4 %s\r\ns=%s\r\nc=IN IP4 %s%s\r\nt=0 0\r\na=tool:PiNDI\r\n"
                   "m=video %d RTP/AVP %d\r\na=rtpmap:%d H264/90000\r\n"
                   "a=fmtp:%d packetization-mode=1;profile-level-id=%02X%02X%02X;sprop-parameter-sets=%s,%s\r\n"
                   "a=framerate:%.4g\r\n",
                   r->v.ssrc, src, r->name, dst, r->multicast ? "/16" : "", port, RTP_PT_VIDEO, RTP_PT_VIDEO,
                   RTP_PT_VIDEO, r->sps[1], r->sps[2], r->sps[3], sps, pps, r->fps);
    if (r->audio && len > 0 && len < (int)sizeof buf)
        snprintf(buf + len, sizeof buf - (size_t)len,
                 "m=audio %d RTP/AVP %d\r\na=rtpmap:%d L16/48000/2\r\na=ptime:5\r\n", port + 2, RTP_PT_AUDIO,
                 RTP_PT_AUDIO);
    write_file_atomic(r->sdp_path, buf);
}
