/* H.264 SPS parsing: the picture size. */
#include "h264_sps.h"

/* Exp-Golomb bit reader over an RBSP (emulation prevention bytes removed). */
struct bits { const uint8_t *p; size_t n, i; bool bad; };

static unsigned bits_u(struct bits *b, int k)
{
    unsigned v = 0;
    while (k--) {
        if (b->i >= b->n * 8) {
            b->bad = true;
            return 0;
        }
        v = v << 1 | (b->p[b->i / 8] >> (7 - b->i % 8) & 1);
        b->i++;
    }
    return v;
}

static unsigned bits_ue(struct bits *b)
{
    int z = 0;
    while (!b->bad && !bits_u(b, 1) && z < 32)
        z++;
    return z >= 32 ? (b->bad = true, 0) : ((1u << z) - 1 + bits_u(b, z));
}

static int bits_se(struct bits *b)
{
    unsigned v = bits_ue(b);
    return v & 1 ? (int)((v + 1) / 2) : -(int)(v / 2);
}

/* The picture size an SPS describes (cropping applied). */
bool sps_size(const uint8_t *nal, size_t len, int *w, int *h)
{
    uint8_t rbsp[256];
    size_t n = 0;
    int zeros = 0;
    for (size_t i = 1; i < len && n < sizeof rbsp; i++) { /* after the NAL header */
        if (zeros >= 2 && nal[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = nal[i] ? 0 : zeros + 1;
        rbsp[n++] = nal[i];
    }
    struct bits b = { rbsp, n, 0, false };
    unsigned profile = bits_u(&b, 8);
    bits_u(&b, 16); /* constraint flags, level */
    bits_ue(&b);    /* seq_parameter_set_id */
    unsigned chroma = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        chroma = bits_ue(&b);
        if (chroma == 3)
            bits_u(&b, 1); /* separate_colour_plane_flag */
        bits_ue(&b);       /* bit depths */
        bits_ue(&b);
        bits_u(&b, 1);     /* qpprime_y_zero_transform_bypass_flag */
        if (bits_u(&b, 1)) /* scaling matrices */
            for (int i = 0; i < (chroma == 3 ? 12 : 8) && !b.bad; i++)
                if (bits_u(&b, 1))
                    for (int j = 0, last = 8, next = 8; j < (i < 6 ? 16 : 64) && !b.bad; j++) {
                        if (next)
                            next = (last + bits_se(&b) + 256) % 256;
                        last = next ? next : last;
                    }
    }
    bits_ue(&b); /* log2_max_frame_num_minus4 */
    unsigned poc = bits_ue(&b);
    if (poc == 0) {
        bits_ue(&b);
    } else if (poc == 1) {
        bits_u(&b, 1);
        bits_se(&b);
        bits_se(&b);
        for (unsigned i = 0, k = bits_ue(&b); i < k && !b.bad; i++)
            bits_se(&b);
    }
    bits_ue(&b);   /* max_num_ref_frames */
    bits_u(&b, 1); /* gaps_in_frame_num_value_allowed_flag */
    unsigned mbw = bits_ue(&b) + 1, mbh = bits_ue(&b) + 1, frames_only = bits_u(&b, 1);
    if (!frames_only)
        bits_u(&b, 1); /* mb_adaptive_frame_field_flag */
    bits_u(&b, 1);     /* direct_8x8_inference_flag */
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (bits_u(&b, 1)) {
        cl = bits_ue(&b);
        cr = bits_ue(&b);
        ct = bits_ue(&b);
        cb = bits_ue(&b);
    }
    unsigned ux = chroma == 1 || chroma == 2 ? 2 : 1, uy = (chroma == 1 ? 2 : 1) * (2 - frames_only);
    long ww = (long)mbw * 16 - (long)ux * (cl + cr), hh = (long)mbh * 16 * (2 - frames_only) - (long)uy * (ct + cb);
    if (b.bad || ww < 16 || hh < 16 || ww > 8192 || hh > 8192)
        return false;
    *w = (int)ww;
    *h = (int)hh;
    return true;
}
