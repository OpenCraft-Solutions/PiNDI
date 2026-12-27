/* RTP H.264 depacketizing (RFC 6184) into access units. */
#include "rtp_depack.h"
#include "rtp_net.h"

void depack_append(struct rtp_depack *dp, const uint8_t *a, size_t an, const uint8_t *b, size_t bn)
{
    if (dp->len + an + bn > RTP_MAX_AU) {
        dp->broken = true;
        return;
    }
    memcpy(dp->au + dp->len, a, an);
    if (bn)
        memcpy(dp->au + dp->len + an, b, bn);
    dp->len += an + bn;
}

/* A complete NAL unit (single, or from a STAP-A) or the start of a fragmented one. */
static void depack_nal(struct rtp_depack *dp, const uint8_t *nal, size_t n, bool whole)
{
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    int type = nal[0] & 0x1f;
    dp->key |= type == 5;
    if (whole && type == 7 && n <= sizeof dp->sps) {
        if (n != dp->sps_len || memcmp(dp->sps, nal, n))
            dp->new_sps = true;
        memcpy(dp->sps, nal, n);
        dp->sps_len = n;
        dp->has_ps = dp->pps_len > 0;
    } else if (whole && type == 8 && n <= sizeof dp->pps) {
        memcpy(dp->pps, nal, n);
        dp->pps_len = n;
        dp->has_ps = dp->sps_len > 0;
    }
    depack_append(dp, sc, sizeof sc, nal, n);
}

/* The picture is complete: is it worth decoding? */
bool depack_finish(struct rtp_depack *dp)
{
    dp->started = false;
    dp->fu = false;
    bool ok = dp->len && !dp->broken && (dp->key || !dp->resync);
    if (dp->broken)
        dp->resync = true;
    else if (ok && dp->key)
        dp->resync = false;
    dp->done = true; /* reset when the next packet comes */
    if (!ok)
        return false;
    /* A keyframe without parameter sets of its own (they came out of band, or earlier): the last ones first. */
    if (dp->key && !dp->has_ps && dp->sps_len && dp->pps_len && dp->sps_len + dp->pps_len + 8 <= RTP_HEADROOM) {
        uint8_t *p = dp->au - (dp->sps_len + dp->pps_len + 8);
        memcpy(p, "\0\0\0\1", 4);
        memcpy(p + 4, dp->sps, dp->sps_len);
        memcpy(p + 4 + dp->sps_len, "\0\0\0\1", 4);
        memcpy(p + 8 + dp->sps_len, dp->pps, dp->pps_len);
        dp->len += dp->sps_len + dp->pps_len + 8;
        dp->au = p;
    }
    memset(dp->au + dp->len, 0, RTP_PAD);
    return true;
}

void depack_restart(struct rtp_depack *dp)
{
    dp->done = dp->started = dp->fu = false;
    dp->au = dp->buf + RTP_HEADROOM;
    dp->len = 0;
    dp->broken = dp->key = dp->has_ps = false;
}

/* One video packet. RTP_AU: a picture is ready in dp->au / dp->len (dp->key: a keyframe), until the
 * next call. */
int depack_packet(struct rtp_depack *dp, const uint8_t *p, size_t n)
{
    if (dp->done)
        depack_restart(dp);
    size_t off, len;
    if (!rtp_header(p, n, &off, &len) || !len)
        return RTP_NONE;
    uint16_t seq = (uint16_t)(p[2] << 8 | p[3]);
    uint32_t ts = get32(p + 4), ssrc = get32(p + 8);
    bool marker = p[1] & 0x80;
    if (dp->seq_known && ssrc != dp->ssrc) { /* another sender, or it restarted */
        depack_restart(dp);
        dp->seq_known = false;
        dp->resync = true;
    }
    int16_t gap = dp->seq_known ? (int16_t)(seq - dp->next_seq) : 0;
    if (gap < 0 && gap > -1000)
        return RTP_NONE; /* late or repeated: its picture has been dealt with */
    if (dp->started && ts != dp->ts) {
        /* A new picture before the last one's marked end: that end is what's missing - or the sender
         * doesn't mark ends, and with no gap the picture is complete. */
        if (gap)
            dp->broken = true;
        if (depack_finish(dp))
            return RTP_AU_AGAIN; /* this packet again, once that picture is dealt with */
        depack_restart(dp);
    }
    if (gap) {
        dp->lost += gap > 0 ? (uint64_t)gap : 1;
        dp->broken = dp->resync = true;
    }
    dp->seq_known = true;
    dp->ssrc = ssrc;
    dp->next_seq = (uint16_t)(seq + 1);
    dp->ts = ts;
    dp->started = true;

    const uint8_t *pl = p + off;
    int type = pl[0] & 0x1f;
    if (type >= 1 && type <= 23) {
        depack_nal(dp, pl, len, true);
    } else if (type == 24) { /* STAP-A: several units, each after its 16-bit size */
        size_t at = 1;
        while (at + 2 < len) {
            size_t s = (size_t)pl[at] << 8 | pl[at + 1];
            at += 2;
            if (!s || at + s > len) {
                dp->broken = true;
                break;
            }
            depack_nal(dp, pl + at, s, true);
            at += s;
        }
    } else if (type == 28 && len > 2) { /* FU-A: one unit in pieces */
        bool start = pl[1] & 0x80, end = pl[1] & 0x40;
        if (start) {
            uint8_t hdr = (uint8_t)((pl[0] & 0xe0) | (pl[1] & 0x1f));
            depack_nal(dp, &hdr, 1, false);
            depack_append(dp, pl + 2, len - 2, NULL, 0);
            dp->fu = !end;
        } else if (dp->fu) {
            depack_append(dp, pl + 2, len - 2, NULL, 0);
            dp->fu = !end;
        } else {
            dp->broken = true; /* its start is missing */
        }
    } else {
        dp->broken = true; /* FU-B, STAP-B, MTAP: not used for live streams */
    }
    if (marker && depack_finish(dp))
        return RTP_AU;
    return RTP_NONE;
}
