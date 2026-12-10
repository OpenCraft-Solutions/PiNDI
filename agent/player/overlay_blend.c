/* The overlay for NDI PROGRAM: taken and blended. */
#include "overlay_blend.h"
#include "multiview.h"
#include "uyvy.h"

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

/* The overlay (gw x gh = the view's size) over a view on the canvas, by their alpha (straight, as NDI sends it). */
void mv_ovl_blend(uint8_t *cv, const struct mv_view *vw, const uint8_t *gy, const uint8_t *ga)
{
    for (int y = 0; y < vw->h; y++) {
        const uint8_t *a = ga + (size_t)y * vw->w;
        int x0, x1;
        alpha_span(a, vw->w, &x0, &x1);
        uint8_t *d = cv + (size_t)(vw->y + y) * MV_W * 2 + (size_t)(vw->x + x0) * 2;
        const uint8_t *g = gy + (size_t)y * vw->w * 2 + (size_t)x0 * 2;
        for (int x = x0; x < x1; x += 2, d += 4, g += 4) {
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
