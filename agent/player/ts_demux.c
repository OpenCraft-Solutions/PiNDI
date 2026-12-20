/* MPEG transport stream demuxing. */
#include "ts_demux.h"
#include "rtp_depack.h"
#include "srt_url.h"

void ts_reset(struct ts_demux *t)
{
    t->v.on = t->a.on = t->v.cc_known = t->a.cc_known = false;
    t->part_n = 0;
}

static int64_t ts_pts(const uint8_t *p)
{
    return (int64_t)(p[0] >> 1 & 7) << 30 | (int64_t)p[1] << 22 | (int64_t)(p[2] >> 1) << 15 | (int64_t)p[3] << 7 |
           p[4] >> 1;
}

/* A PSI section from a packet's payload (pointer field first); its length up to the CRC, 0 if it isn't
 * table tid or doesn't fit the packet (PiNDI's and most encoders' sections fit one). */
static size_t ts_section(const uint8_t *pl, size_t n, int tid, const uint8_t **sec)
{
    if (!n || (size_t)pl[0] + 1 + 3 > n)
        return 0;
    const uint8_t *s = pl + 1 + pl[0];
    size_t len = (size_t)(s[1] & 0x0f) << 8 | s[2];
    if (s[0] != tid || len < 9 || s + 3 + len > pl + n)
        return 0;
    *sec = s;
    return 3 + len - 4;
}

static void ts_psi(struct ts_demux *t, int pid, const uint8_t *pl, size_t n)
{
    const uint8_t *s;
    size_t len;
    if (pid == 0 && (len = ts_section(pl, n, 0x00, &s))) {
        for (size_t i = 8; i + 4 <= len; i += 4) {
            int prog = s[i] << 8 | s[i + 1], pmt = (s[i + 2] & 0x1f) << 8 | s[i + 3];
            if (prog) { /* the first program */
                if (pmt != t->pmt_pid)
                    t->v.pid = t->a.pid = -1;
                t->pmt_pid = pmt;
                break;
            }
        }
    } else if (pid == t->pmt_pid && (len = ts_section(pl, n, 0x02, &s)) && len >= 12) {
        int vpid = -1, apid = -1, vtype = 0, atype = TA_NONE, rank = 0;
        const char *aname = "";
        for (size_t i = 12 + ((size_t)(s[10] & 0x0f) << 8 | s[11]); i + 5 <= len;) {
            int type = s[i], epid = (s[i + 1] & 0x1f) << 8 | s[i + 2];
            size_t il = (size_t)(s[i + 3] & 0x0f) << 8 | s[i + 4];
            const uint8_t *d = s + i + 5;
            bool bssd = false, ac3 = type == 0x81;
            for (size_t k = 0; k + 2 <= il && i + 5 + k + 2 + d[k + 1] <= len; k += 2 + d[k + 1]) {
                bssd |= d[k] == 0x05 && d[k + 1] >= 4 && !memcmp(d + k + 2, "BSSD", 4);
                ac3 |= d[k] == 0x6a || d[k] == 0x7a; /* AC-3, E-AC-3 */
            }
            if (vpid < 0 && type == 0x1b) { /* H.264 */
                vpid = epid;
                vtype = type;
            } else if (vpid < 0 && !vtype && (type == 0x24 || type == 0x02 || type == 0x10)) {
                vtype = type; /* HEVC, MPEG-2, MPEG-4 video: said not to play */
            }
            /* Audio: 302M, else AAC, else whatever there is (said not to play). */
            int r = bssd ? 3 : type == 0x0f ? 2 : ac3 || type == 0x03 || type == 0x04 || type == 0x11 ? 1 : 0;
            if (r > rank) {
                rank = r;
                apid = epid;
                atype = r == 3 ? TA_S302M : r == 2 ? TA_AAC : TA_OTHER;
                aname = ac3 ? "AC-3" : type == 0x11 ? "AAC (LATM)" : r == 1 ? "MPEG audio" : "";
            }
            i += 5 + il;
        }
        if (vpid != t->v.pid) {
            t->v.pid = vpid;
            t->v.on = t->v.cc_known = false;
        }
        if (apid != t->a.pid) {
            t->a.pid = apid;
            t->a.on = t->a.cc_known = false;
        }
        t->video_type = vtype;
        t->audio_type = atype;
        snprintf(t->audio_name, sizeof t->audio_name, "%s", aname);
    } else if (pid == 0x11 && (len = ts_section(pl, n, 0x42, &s))) {
        for (size_t i = 11; i + 5 <= len;) { /* services */
            size_t dl = (size_t)(s[i + 3] & 0x0f) << 8 | s[i + 4];
            for (size_t k = i + 5; k + 2 <= i + 5 + dl && k + 2 + s[k + 1] <= len; k += 2 + s[k + 1]) {
                if (s[k] != 0x48 || s[k + 1] < 3)
                    continue;
                size_t pl_ = s[k + 3], nl = k + 4 + pl_ < len ? s[k + 4 + pl_] : 0;
                if (4 + pl_ + 1 + nl > (size_t)s[k + 1] + 2)
                    continue;
                t->pindi = pl_ == 5 && !memcmp(s + k + 4, "PiNDI", 5);
                snprintf(t->service, sizeof t->service, "%.*s", (int)nl, (const char *)s + k + 5 + pl_);
                return;
            }
            i += 5 + dl;
        }
    }
}

/* A complete H.264 PES: what depack_nal notes of each NAL unit, then whether it is worth decoding. */
static bool ts_video_done(struct rtp_depack *dp)
{
    const uint8_t *d = dp->au;
    size_t len = dp->len, i = 0;
    while (i + 3 < len) {
        while (i + 3 < len && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1))
            i++;
        if (i + 3 >= len)
            break;
        size_t s = i + 3, e = s;
        while (e + 3 <= len && !(d[e] == 0 && d[e + 1] == 0 && d[e + 2] == 1))
            e++;
        if (e + 3 > len)
            e = len;
        i = e;
        while (e > s && d[e - 1] == 0)
            e--;
        if (e == s)
            continue;
        int type = d[s] & 0x1f;
        size_t n = e - s;
        dp->key |= type == 5;
        if (type == 7 && n <= sizeof dp->sps) {
            if (n != dp->sps_len || memcmp(dp->sps, d + s, n))
                dp->new_sps = true;
            memcpy(dp->sps, d + s, n);
            dp->sps_len = n;
            dp->has_ps = dp->pps_len > 0;
        } else if (type == 8 && n <= sizeof dp->pps) {
            memcpy(dp->pps, d + s, n);
            dp->pps_len = n;
            dp->has_ps = dp->sps_len > 0;
        }
    }
    return depack_finish(dp);
}

/* One TS packet. TS_VIDEO: a picture is ready in dp (until the next call); TS_AUDIO: an audio PES in
 * t->abuf / t->alen; both with t->done_pts. */
int ts_packet(struct ts_demux *t, struct rtp_depack *dp, const uint8_t *p)
{
    if (p[0] != 0x47 || (p[1] & 0x80)) /* not a packet; transport error */
        return TS_NONE;
    bool pusi = p[1] & 0x40;
    int pid = (p[1] & 0x1f) << 8 | p[2], afc = p[3] >> 4 & 3;
    size_t off = 4;
    bool disc = false;
    if (afc & 2) {
        off += 1 + (size_t)p[4];
        disc = p[4] && (p[5] & 0x80); /* the sender says the counter jumps */
    }
    if (!(afc & 1) || off >= 188)
        return TS_NONE;
    const uint8_t *pl = p + off;
    size_t n = 188 - off;
    if (pid == 0 || pid == 0x11 || pid == t->pmt_pid) {
        if (pusi)
            ts_psi(t, pid, pl, n);
        return TS_NONE;
    }
    bool video = pid == t->v.pid;
    struct ts_pes *s = video ? &t->v : pid == t->a.pid ? &t->a : NULL;
    if (!s)
        return TS_NONE;
    uint8_t cc = p[3] & 15;
    if (s->cc_known && cc == s->cc && !disc)
        return TS_NONE; /* sent twice */
    bool gap = s->cc_known && cc != ((s->cc + 1) & 15) && !disc;
    if (pusi && s->on) { /* the previous PES ends here */
        s->on = false;
        t->done_pts = s->pts;
        if (video) {
            if (gap || s->want)
                dp->broken = true; /* its end is missing */
            if (ts_video_done(dp))
                return TS_VIDEO_AGAIN;
        } else if (!gap && !s->want) {
            return TS_AUDIO_AGAIN;
        }
    }
    s->cc = cc;
    s->cc_known = true;
    if (gap) {
        t->cc_errors++;
        if (video) {
            dp->broken |= s->on;
            dp->resync = true;
        } else {
            s->on = false;
        }
    }
    if (pusi) {
        if (n < 9 || pl[0] || pl[1] || pl[2] != 1 || (size_t)9 + pl[8] > n)
            return TS_NONE;
        size_t plen = (size_t)pl[4] << 8 | pl[5], hl = 9 + (size_t)pl[8];
        s->pts = (pl[7] & 0x80) && pl[8] >= 5 ? ts_pts(pl + 9) : -1;
        s->want = plen ? (plen + 6 > hl ? plen + 6 - hl : 0) : 0;
        if (plen && !s->want)
            return TS_NONE;
        s->got = 0;
        s->on = true;
        if (video)
            depack_restart(dp);
        else
            t->alen = 0;
        pl += hl;
        n -= hl;
    }
    if (!s->on)
        return TS_NONE;
    if (s->want && s->got + n > s->want)
        n = s->want - s->got;
    if (video) {
        depack_append(dp, pl, n, NULL, 0);
    } else if (t->alen + n <= TS_PES_MAX) {
        memcpy(t->abuf + t->alen, pl, n);
        t->alen += n;
    } else {
        s->on = false;
        return TS_NONE;
    }
    s->got += n;
    if (s->want && s->got >= s->want) {
        s->on = false;
        t->done_pts = s->pts;
        return video ? (ts_video_done(dp) ? TS_VIDEO : TS_NONE) : TS_AUDIO;
    }
    return TS_NONE;
}
