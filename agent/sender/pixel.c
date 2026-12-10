/* Pixel format conversions to UYVY, and full range to video range. */
#include "pixel.h"

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

/* ------------------------------------------------------------------ pixel conversion */

/* YUYV -> UYVY: swap each byte pair. */
void yuyv_to_uyvy(const uint8_t *s, uint8_t *d, size_t bytes)
{
    size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; i + 16 <= bytes; i += 16)
        vst1q_u8(d + i, vrev16q_u8(vld1q_u8(s + i)));
#endif
    for (; i + 2 <= bytes; i += 2) {
        d[i] = s[i + 1];
        d[i + 1] = s[i];
    }
}

/* Planar 4:2:2 (Y, U, V rows) -> UYVY row. */
void yuv422p_to_uyvy(const uint8_t *y, const uint8_t *u, const uint8_t *v, uint8_t *d, int w)
{
    int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; x + 32 <= w; x += 32) {
        uint8x16x2_t yy = vld2q_u8(y + x); /* even, odd luma */
        uint8x16x4_t o = { { vld1q_u8(u + x / 2), yy.val[0], vld1q_u8(v + x / 2), yy.val[1] } };
        vst4q_u8(d + x * 2, o);
    }
#endif
    for (; x + 2 <= w; x += 2) {
        d[x * 2] = u[x / 2];
        d[x * 2 + 1] = y[x];
        d[x * 2 + 2] = v[x / 2];
        d[x * 2 + 3] = y[x + 1];
    }
}

/* YUYV / UYVY -> planar 4:2:2. */
void packed_to_422p(const uint8_t *s, uint8_t *y, uint8_t *u, uint8_t *v, int w, bool uyvy)
{
    int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; x + 32 <= w; x += 32) {
        uint8x16x4_t p = vld4q_u8(s + x * 2); /* YUYV: Y0 U Y1 V; UYVY: U Y0 V Y1 */
        uint8x16x2_t yy = uyvy ? (uint8x16x2_t){ { p.val[1], p.val[3] } } : (uint8x16x2_t){ { p.val[0], p.val[2] } };
        vst2q_u8(y + x, yy);
        vst1q_u8(u + x / 2, uyvy ? p.val[0] : p.val[1]);
        vst1q_u8(v + x / 2, uyvy ? p.val[2] : p.val[3]);
    }
#endif
    for (; x + 2 <= w; x += 2) {
        const uint8_t *p = s + x * 2;
        y[x] = p[uyvy ? 1 : 0];
        y[x + 1] = p[uyvy ? 3 : 2];
        u[x / 2] = p[uyvy ? 0 : 1];
        v[x / 2] = p[uyvy ? 2 : 3];
    }
}

/* JPEG (capture cards, webcams) is full range, 0-255; NDI, the H.264 encoder and the display expect
 * video range: black 16, white 235, colour 16-240. Without this, everything below 16 is shown black
 * (in a dark scene from a capture card that was over half the picture). y' = 16 + y * 219/255,
 * c' = 128 + (c - 128) * 224/255, in place, in 8.8 fixed point. */
void full_to_video(uint8_t *p, size_t n, bool chroma)
{
    const int mul = chroma ? 225 : 220, add = chroma ? 128 * 256 - 128 * 225 + 128 : 16 * 256 + 128;
    size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    const uint8x8_t vm = vdup_n_u8((uint8_t)mul);
    const uint16x8_t va = vdupq_n_u16((uint16_t)add);
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(p + i);
        uint16x8_t lo = vmlal_u8(va, vget_low_u8(v), vm), hi = vmlal_u8(va, vget_high_u8(v), vm);
        vst1q_u8(p + i, vcombine_u8(vshrn_n_u16(lo, 8), vshrn_n_u16(hi, 8)));
    }
#endif
    for (; i < n; i++)
        p[i] = (uint8_t)((p[i] * mul + add) >> 8);
}
