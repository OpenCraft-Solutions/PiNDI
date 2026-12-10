/* UYVY pictures: filling, shading, scaling. */
#include "uyvy.h"
#include "multiview.h"

void uyvy_fill(uint8_t *d, int stride, int x, int y, int w, int h, int Y, int U, int V)
{
    x &= ~1;
    for (int r = 0; r < h; r++) {
        uint8_t *p = d + (size_t)(y + r) * stride + (size_t)x * 2;
        for (int c = 0; c < w; c += 2, p += 4) {
            p[0] = (uint8_t)U;
            p[1] = (uint8_t)Y;
            p[2] = (uint8_t)V;
            p[3] = (uint8_t)Y;
        }
    }
}

/* Darker, for a label bar over the picture: 3/8 of the brightness and colour. */
void uyvy_shade(uint8_t *d, int stride, int x, int y, int w, int h)
{
    x &= ~1;
    for (int r = 0; r < h; r++) {
        uint8_t *p = d + (size_t)(y + r) * stride + (size_t)x * 2;
        for (int c = 0; c < w * 2; c += 2) {
            p[c] = (uint8_t)(128 + ((int)p[c] - 128) * 3 / 8);
            p[c + 1] = (uint8_t)(16 + ((int)p[c + 1] - 16) * 3 / 8);
        }
    }
}

/* Nearest-neighbour scaling of a UYVY picture (s: sw x sh, ss bytes a row) to dw x dh at d (ds bytes a row).
 * Luma per pixel, chroma per pair from the left pixel's macropixel. dw is even. */
void uyvy_scale(const uint8_t *s, int sw, int sh, int ss, uint8_t *d, int dw, int dh, int ds)
{
    if (sw == 2 * dw && sh == 2 * dh && !(dw & 1)) { /* half the size (the multiview's large views): the same
                                                       * pixels as below, without the table */
        for (int y = 0; y < dh; y++) {
            const uint8_t *sr = s + (size_t)(2 * y) * ss;
            uint8_t *dr = d + (size_t)y * ds;
            for (int x = 0; x < dw; x += 2, sr += 8, dr += 4) {
                dr[0] = sr[0];
                dr[1] = sr[1];
                dr[2] = sr[2];
                dr[3] = sr[5];
            }
        }
        return;
    }
    int xm[MV_W];
    for (int x = 0; x < dw; x++)
        xm[x] = (int)((int64_t)x * sw / dw);
    for (int y = 0; y < dh; y++) {
        const uint8_t *sr = s + (size_t)((int64_t)y * sh / dh) * ss;
        uint8_t *dr = d + (size_t)y * ds;
        for (int x = 0; x < dw; x += 2, dr += 4) {
            int s0 = xm[x], s1 = xm[x + 1];
            const uint8_t *m = sr + (size_t)(s0 & ~1) * 2;
            dr[0] = m[0];
            dr[1] = sr[s0 * 2 + 1];
            dr[2] = m[2];
            dr[3] = sr[s1 * 2 + 1];
        }
    }
}

/* The same from 32-bit RGB (a source with alpha arrives as BGRA; alpha is ignored), to BT.709 video range. */
void rgb_scale(const uint8_t *s, int sw, int sh, int ss, bool bgr, uint8_t *d, int dw, int dh, int ds)
{
    int xm[MV_W];
    for (int x = 0; x < dw; x++)
        xm[x] = (int)((int64_t)x * sw / dw);
    int ri = bgr ? 2 : 0, bi = bgr ? 0 : 2;
    for (int y = 0; y < dh; y++) {
        const uint8_t *sr = s + (size_t)((int64_t)y * sh / dh) * ss;
        uint8_t *dr = d + (size_t)y * ds;
        for (int x = 0; x < dw; x += 2, dr += 4) {
            const uint8_t *p0 = sr + (size_t)xm[x] * 4, *p1 = sr + (size_t)xm[x + 1] * 4;
            int r = p0[ri], g = p0[1], b = p0[bi];
            dr[1] = (uint8_t)(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
            dr[0] = (uint8_t)((-26 * r - 87 * g + 112 * b + 128 * 256 + 128) >> 8);
            dr[2] = (uint8_t)((112 * r - 102 * g - 10 * b + 128 * 256 + 128) >> 8);
            dr[3] = (uint8_t)(((47 * p1[ri] + 157 * p1[1] + 16 * p1[bi] + 128) >> 8) + 16);
        }
    }
}
