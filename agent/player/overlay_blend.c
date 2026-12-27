/* The overlay for NDI PROGRAM: taken and blended. */
#include "overlay_blend.h"
#include "multiview.h"
#include "uyvy.h"

#ifdef __SSE2__
#include <emmintrin.h>
#endif

/* The overlay for NDI PROGRAM: a picture with alpha, gw x gh, as UYVY (gy) and an alpha per pixel (ga). From a 32-bit RGB frame, scaled in its aspect ratio (the rest clear); false: the frame
 * has no alpha (a UYVY frame), nothing to put over the views. */
bool mv_ovl_take(const NDIlib_video_frame_v2_t *v, uint8_t *gy, uint8_t *ga, int gw, int gh)
{
    uint32_t cc = (uint32_t)v->FourCC;
    bool bgr = cc == NDIlib_FourCC_video_type_BGRA, rgb = cc == NDIlib_FourCC_video_type_RGBA;
    if ((!bgr && !rgb) || v->xres < 2 || v->yres < 2)
        return false;
    double ar = v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)v->xres / v->yres;
    int dw = gw, dh = (int)lround(gw / ar);
    if (dh > gh) {
        dh = gh;
        dw = (int)lround(gh * ar);
    }
    dw &= ~1;
    if (dw < 2 || dh < 1)
        return false;
    int dx = ((gw - dw) / 2) & ~1, dy = (gh - dh) / 2;
    if (dw != gw || dh != gh)
        memset(ga, 0, (size_t)gw * gh);
    rgb_scale(v->p_data, v->xres, v->yres, v->line_stride_in_bytes, bgr, gy + (size_t)dy * gw * 2 + (size_t)dx * 2,
              dw, dh, gw * 2);
    int xm[MV_W];
    for (int x = 0; x < dw; x++)
        xm[x] = (int)((int64_t)x * v->xres / dw);
    for (int y = 0; y < dh; y++) {
        const uint8_t *sr = (const uint8_t *)v->p_data + (size_t)((int64_t)y * v->yres / dh) * v->line_stride_in_bytes;
        uint8_t *ar_ = ga + (size_t)(dy + y) * gw + dx;
        for (int x = 0; x < dw; x++)
            ar_[x] = sr[(size_t)xm[x] * 4 + 3];
    }
    return true;
}

/* The pixels [*x0, *x1) of alpha row a (n pixels, n even) hold all its non-zero ones, at even bounds; 0, 0 if
 * none. Overlays are mostly clear (a lower third: most rows, and most of each row): 8 bytes at a time. */
static void alpha_span(const uint8_t *a, int n, int *x0, int *x1)
{
    int i = 0, j = n;
    uint64_t w;
    for (; i + 8 <= n; i += 8) {
        memcpy(&w, a + i, 8);
        if (w)
            break;
    }
    while (i < n && !a[i])
        i++;
    if (i >= n) {
        *x0 = *x1 = 0;
        return;
    }
    for (; j - 8 >= i; j -= 8) {
        memcpy(&w, a + j - 8, 8);
        if (w)
            break;
    }
    while (j > i && !a[j - 1])
        j--;
    *x0 = i & ~1;
    *x1 = (j + 1) & ~1;
}

/* v / 255, rounded down, for v up to 255 * 255 + 127 (exact there), without dividing. */
#define DIV255(v) (((v) + 1 + ((v) >> 8)) >> 8)

#ifdef __SSE2__
/* n pixels (UYVY d, by g and alpha a, as mv_ovl_blend below and to the same values), 8 at a time: clear runs
 * skipped, opaque ones copied. Returns how many pixels it did (a multiple of 8). */
static int ovl_blend_sse2(uint8_t *d, const uint8_t *g, const uint8_t *a, int n)
{
    const __m128i z = _mm_setzero_si128(), lo16 = _mm_set1_epi32(0xffff), c255 = _mm_set1_epi16(255),
                  c127 = _mm_set1_epi16(127), c1 = _mm_set1_epi16(1);
    int i = 0;
    for (; i + 8 <= n; i += 8, d += 16, g += 16) {
        uint64_t w;
        memcpy(&w, a + i, 8);
        if (!w)
            continue;
        if (w == ~(uint64_t)0) {
            memcpy(d, g, 16);
            continue;
        }
        /* Alpha for each byte of U Y0 V Y1: (a0 + a1 + 1) / 2 for U and V, a0 and a1 for the Ys. */
        __m128i aw = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(a + i)), z); /* a0..a7 */
        __m128i ev = _mm_and_si128(aw, lo16), od = _mm_srli_epi32(aw, 16);
        __m128i ac = _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(ev, od), _mm_set1_epi32(1)), 1);
        __m128i pa = _mm_or_si128(ac, _mm_slli_epi32(ev, 16)), pb = _mm_or_si128(ac, _mm_slli_epi32(od, 16));
        __m128i al[2] = { _mm_unpacklo_epi32(pa, pb), _mm_unpackhi_epi32(pa, pb) };
        __m128i dv = _mm_loadu_si128((const __m128i *)d), gv = _mm_loadu_si128((const __m128i *)g), o[2];
        for (int h = 0; h < 2; h++) {
            __m128i dd = h ? _mm_unpackhi_epi8(dv, z) : _mm_unpacklo_epi8(dv, z);
            __m128i gg = h ? _mm_unpackhi_epi8(gv, z) : _mm_unpacklo_epi8(gv, z);
            __m128i v = _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(dd, _mm_sub_epi16(c255, al[h])),
                                                    _mm_mullo_epi16(gg, al[h])), c127);
            o[h] = _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(v, c1), _mm_srli_epi16(v, 8)), 8); /* DIV255 */
        }
        _mm_storeu_si128((__m128i *)d, _mm_packus_epi16(o[0], o[1]));
    }
    return i;
}
#endif

/* The overlay (gw x gh = the view's size) over a view on the canvas, by their alpha (straight, as NDI sends it). */
void mv_ovl_blend(uint8_t *cv, const struct mv_view *vw, const uint8_t *gy, const uint8_t *ga)
{
    for (int y = 0; y < vw->h; y++) {
        const uint8_t *a = ga + (size_t)y * vw->w;
        int x0, x1;
        alpha_span(a, vw->w, &x0, &x1);
        uint8_t *d = cv + (size_t)(vw->y + y) * MV_W * 2 + (size_t)(vw->x + x0) * 2;
        const uint8_t *g = gy + (size_t)y * vw->w * 2 + (size_t)x0 * 2;
        int x = x0;
#ifdef __SSE2__
        x += ovl_blend_sse2(d, g, a + x0, x1 - x0);
        d += (x - x0) * 2;
        g += (x - x0) * 2;
#endif
        for (; x < x1; x += 2, d += 4, g += 4) {
            unsigned a0 = a[x], a1 = a[x + 1], ac = (a0 + a1 + 1) / 2;
            if (!a0 && !a1)
                continue;
            d[0] = (uint8_t)DIV255(d[0] * (255 - ac) + g[0] * ac + 127);
            d[1] = (uint8_t)DIV255(d[1] * (255 - a0) + g[1] * a0 + 127);
            d[2] = (uint8_t)DIV255(d[2] * (255 - ac) + g[2] * ac + 127);
            d[3] = (uint8_t)DIV255(d[3] * (255 - a1) + g[3] * a1 + 127);
        }
    }
}
