/* MPEG transport stream muxing. */
#include "ts_mux.h"
#include "rtp_out.h"
#include "srt_peer.h"
#include "srt_url.h"

static uint32_t crc32_mpeg(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffff;
    while (n--) {
        c ^= (uint32_t)*p++ << 24;
        for (int k = 0; k < 8; k++)
            c = c & 0x80000000 ? c << 1 ^ 0x04c11db7 : c << 1;
    }
    return c;
}

/* One TS packet: up to n bytes of p (returns how many), with an adaptation field for af_flags (0x40 random
 * access, 0x10 with the PCR pcr) or to fill the packet. */
static size_t ts_packet(struct srt_out *s, struct ts_msg *m, uint16_t pid, uint8_t *cc, bool start, int af_flags,
                        int64_t pcr, const uint8_t *p, size_t n)
{
    uint8_t *t = m->b + m->n * 188;
    size_t hdr = af_flags ? (af_flags & 0x10 ? 7 : 1) : 0; /* flags byte, PCR */
    size_t room = 184 - (hdr ? 1 + hdr : 0);
    size_t take = n < room ? n : room, left = room - take;
    size_t af = hdr ? 1 + hdr + left : left; /* adaptation field bytes, its length byte included */
    t[0] = 0x47;
    t[1] = (uint8_t)((start ? 0x40 : 0) | pid >> 8);
    t[2] = (uint8_t)pid;
    t[3] = (uint8_t)((af ? 0x30 : 0x10) | (*cc & 15));
    (*cc)++;
    if (af) {
        t[4] = (uint8_t)(af - 1);
        if (af >= 2) {
            t[5] = (uint8_t)af_flags;
            size_t at = 6;
            if (af_flags & 0x10) {
                uint64_t b = (uint64_t)pcr & 0x1ffffffffULL;
                t[6] = (uint8_t)(b >> 25);
                t[7] = (uint8_t)(b >> 17);
                t[8] = (uint8_t)(b >> 9);
                t[9] = (uint8_t)(b >> 1);
                t[10] = (uint8_t)((b & 1) << 7 | 0x7e);
                t[11] = 0;
                at = 12;
            }
            memset(t + at, 0xff, 4 + af - at);
        }
    }
    memcpy(t + 4 + af, p, take);
    if (++m->n == TS_MSG)
        srt_flush(s, m);
    return take;
}

/* A PSI section in one packet (pointer field first, 0xFF after). */
static void ts_section(struct srt_out *s, uint16_t pid, uint8_t *cc, uint8_t *sec, size_t len)
{
    uint32_t crc = crc32_mpeg(sec, len);
    put32(sec + len, crc);
    uint8_t p[184];
    memset(p, 0xff, sizeof p);
    p[0] = 0;
    memcpy(p + 1, sec, len + 4);
    ts_packet(s, &s->vm, pid, cc, true, 0, 0, p, sizeof p);
}

/* PAT, PMT and SDT: before each keyframe, and every half second. */
void ts_psi(struct srt_out *s)
{
    uint8_t sec[180];
    static const uint8_t pat[] = { 0x00, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe0 | TS_PID_PMT >> 8, TS_PID_PMT & 0xff };
    memcpy(sec, pat, sizeof pat);
    ts_section(s, 0, &s->cc_pat, sec, sizeof pat);

    size_t n = 0;
    uint8_t *p = sec;
    p[n++] = 0x02;
    n += 2; /* section length */
    p[n++] = 0;
    p[n++] = 1; /* program 1 */
    p[n++] = 0xc1;
    p[n++] = 0;
    p[n++] = 0;
    p[n++] = 0xe0 | TS_PID_VIDEO >> 8; /* PCR PID */
    p[n++] = TS_PID_VIDEO & 0xff;
    p[n++] = 0xf0;
    p[n++] = 0; /* no program descriptors */
    p[n++] = 0x1b; /* H.264 */
    p[n++] = 0xe0 | TS_PID_VIDEO >> 8;
    p[n++] = TS_PID_VIDEO & 0xff;
    p[n++] = 0xf0;
    p[n++] = 0;
    if (s->audio) {
        static const uint8_t a[] = { 0x06, 0xe0 | TS_PID_AUDIO >> 8, TS_PID_AUDIO & 0xff, 0xf0, 6,
                                     0x05, 4, 'B', 'S', 'S', 'D' }; /* registration: SMPTE 302M */
        memcpy(p + n, a, sizeof a);
        n += sizeof a;
    }
    p[1] = (uint8_t)(0xb0 | (n + 4 - 3) >> 8);
    p[2] = (uint8_t)(n + 4 - 3);
    ts_section(s, TS_PID_PMT, &s->cc_pmt, sec, n);

    size_t nl = strlen(s->name) > 64 ? 64 : strlen(s->name);
    n = 0;
    p[n++] = 0x42; /* SDT, this stream */
    n += 2;
    p[n++] = 0;
    p[n++] = 1;
    p[n++] = 0xc1;
    p[n++] = 0;
    p[n++] = 0;
    p[n++] = 0xff;
    p[n++] = 0x01; /* original network */
    p[n++] = 0xff;
    p[n++] = 0;
    p[n++] = 1; /* service 1 */
    p[n++] = 0xfc;
    size_t dl = 2 + 3 + 5 + nl;
    p[n++] = (uint8_t)(0x80 | dl >> 8); /* running */
    p[n++] = (uint8_t)dl;
    p[n++] = 0x48; /* service descriptor */
    p[n++] = (uint8_t)(dl - 2);
    p[n++] = 0x01; /* digital television */
    p[n++] = 5;
    memcpy(p + n, "PiNDI", 5);
    n += 5;
    p[n++] = (uint8_t)nl;
    memcpy(p + n, s->name, nl);
    n += nl;
    p[1] = (uint8_t)(0xf0 | (n + 4 - 3) >> 8);
    p[2] = (uint8_t)(n + 4 - 3);
    ts_section(s, TS_PID_SDT, &s->cc_sdt, sec, n);
    s->psi_ms = now_ms();
}

static void pes_pts(uint8_t *p, int64_t pts)
{
    uint64_t v = (uint64_t)pts & 0x1ffffffffULL;
    p[0] = (uint8_t)(0x21 | (v >> 29 & 0x0e));
    p[1] = (uint8_t)(v >> 22);
    p[2] = (uint8_t)(v >> 14 | 1);
    p[3] = (uint8_t)(v >> 7);
    p[4] = (uint8_t)(v << 1 | 1);
}

/* A PES packet (header, then d) as TS packets. The video's PES length is given whenever it fits 16 bits,
 * so a receiver knows the picture is complete without waiting for the next one. */
void ts_pes(struct srt_out *s, struct ts_msg *m, uint16_t pid, uint8_t *cc, uint8_t sid, int64_t pts90,
                   int af_flags, int64_t pcr, const uint8_t *d, size_t n)
{
    uint8_t h[14] = { 0, 0, 1, sid, 0, 0, 0x84, 0x80, 5 }; /* data aligned, a PTS */
    size_t len = n + 8;
    if (len <= 0xffff) {
        h[4] = (uint8_t)(len >> 8);
        h[5] = (uint8_t)len;
    }
    pes_pts(h + 9, pts90);
    /* The first packet: the header and what fits after it. */
    uint8_t first[184];
    size_t room = 184 - (af_flags ? (af_flags & 0x10 ? 8 : 2) : 0) - sizeof h;
    size_t k = n < room ? n : room;
    memcpy(first, h, sizeof h);
    memcpy(first + sizeof h, d, k);
    ts_packet(s, m, pid, cc, true, af_flags, pcr, first, sizeof h + k);
    for (size_t at = k; at < n;)
        at += ts_packet(s, m, pid, cc, false, 0, 0, d + at, n - at);
    srt_flush(s, m); /* the whole picture or sound out now: no waiting for the next one */
}

int64_t ts90(int64_t t100ns)
{
    return t100ns * 9 / 1000;
}
