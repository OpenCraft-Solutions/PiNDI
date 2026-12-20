/* Encoding pictures with the hardware encoder. */
#include "hwenc_send.h"
#include "capture_mode.h"
#include "hwenc.h"

/* NDIlib_compressed_packet_t (Processing.NDI.Advanced.h): 44 bytes before the frame data. */
#define PKT_HDR 44

/* One encoded frame -> NDI: H.264 Annex B, with SPS/PPS moved to the packet's extra data. */
void hwenc_send(struct hwenc *e, NDIlib_send_instance_t send, const struct mode *m, const uint8_t *data,
                       size_t len, bool key, int64_t timecode)
{
    if (e->pkt_cap < PKT_HDR + len * 2) {
        free(e->pkt);
        e->pkt_cap = PKT_HDR + len * 2 + 65536;
        e->pkt = malloc(e->pkt_cap);
        if (!e->pkt) {
            e->pkt_cap = 0;
            return;
        }
    }
    /* Split into NAL units (start codes 00 00 01 / 00 00 00 01). */
    uint8_t *frame = e->pkt + PKT_HDR, *extra = e->pkt + PKT_HDR + len;
    size_t flen = 0, xlen = 0, i = 0;
    while (i + 3 < len) {
        size_t sc = i;
        while (sc + 3 < len && !(data[sc] == 0 && data[sc + 1] == 0 && data[sc + 2] == 1))
            sc++;
        if (sc + 3 >= len)
            break;
        size_t start = sc > 0 && data[sc - 1] == 0 ? sc - 1 : sc; /* include a 4-byte start code's zero */
        size_t nxt = sc + 3;
        while (nxt + 3 < len && !(data[nxt] == 0 && data[nxt + 1] == 0 && data[nxt + 2] == 1))
            nxt++;
        size_t end = nxt + 3 < len ? (data[nxt - 1] == 0 ? nxt - 1 : nxt) : len;
        int type = data[sc + 3] & 0x1f;
        if (type == 7 || type == 8) {
            memcpy(extra + xlen, data + start, end - start);
            xlen += end - start;
        } else {
            memcpy(frame + flen, data + start, end - start);
            flen += end - start;
        }
        i = end;
    }
    memmove(frame + flen, extra, xlen); /* extra data right after the frame data */
    int64_t pts = (int64_t)e->sent * e->frame_100ns;
    uint8_t *h = e->pkt;
    int32_t ver = PKT_HDR;
    uint32_t cc = NDI_LIB_FOURCC('H', '2', '6', '4'), flags = key ? 1 : 0, ds = (uint32_t)flen,
             es = key ? (uint32_t)xlen : 0;
    uint64_t zero = 0;
    memcpy(h, &ver, 4);
    memcpy(h + 4, &cc, 4);
    memcpy(h + 8, &pts, 8);
    memcpy(h + 16, &pts, 8); /* dts: no B-frames */
    memcpy(h + 24, &zero, 8);
    memcpy(h + 32, &flags, 4);
    memcpy(h + 36, &ds, 4);
    memcpy(h + 40, &es, 4);
    NDIlib_video_frame_v2_t f = {
        .xres = m->w, .yres = m->h,
        .FourCC = (NDIlib_FourCC_video_type_e)NDI_LIB_FOURCC('H', '2', '6', '4'),
        .frame_rate_N = (int)m->den, .frame_rate_D = (int)m->num,
        .frame_format_type = NDIlib_frame_format_type_progressive,
        .timecode = timecode,
        .p_data = e->pkt,
        .data_size_in_bytes = (int)(PKT_HDR + flen + es),
    };
    ndi->send_send_video_v2(send, &f);
    e->sent++;
    e->keys += key;
}
