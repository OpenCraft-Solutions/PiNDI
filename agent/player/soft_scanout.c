/* Software scanout, for displays that can only show RGB at the screen's size (such as a server's
 * onboard graphics): each picture is converted, scaled and letterboxed into a screen-size RGB buffer
 * here, which is what goes on the screen. */
#include "soft_scanout.h"
#include "buffer.h"
#include "output.h"
#include "plane.h"

#include <drm_fourcc.h>

#define MAX_W 8192

static inline uint8_t clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/* Limited-range YCbCr -> XRGB8888 (B, G, R, X in memory). HD (720 lines and up) uses the BT.709
 * colours, SD BT.601, as on a display's own video planes. */
struct coef { int rv, gu, gv, bu; };
static const struct coef C601 = { 409, 100, 208, 516 }, C709 = { 459, 55, 136, 541 };

static inline uint32_t yuv_px(const struct coef *k, int y, int u, int v)
{
    int c = 298 * (y - 16) + 128, d = u - 128, e = v - 128;
    return (uint32_t)clamp8((c + k->rv * e) >> 8) << 16 | (uint32_t)clamp8((c - k->gu * d - k->gv * e) >> 8) << 8 |
           clamp8((c + k->bu * d) >> 8);
}

/* One screen row (dw pixels) from source row sy of b, nearest neighbour: xm[i] = source x. */
static void row(const struct buf *b, int sy, const int *xm, int dw, uint32_t *d)
{
    const struct coef *k = b->h >= 720 ? &C709 : &C601;
    const uint8_t *s = b->map + (size_t)sy * b->pitch;
    switch (b->fmt) {
    case DRM_FORMAT_UYVY:
        for (int i = 0; i < dw; i++) {
            const uint8_t *p = s + (xm[i] & ~1) * 2;
            d[i] = yuv_px(k, p[1 + (xm[i] & 1) * 2], p[0], p[2]);
        }
        break;
    case DRM_FORMAT_NV16:
    case DRM_FORMAT_NV12: {
        int cy = b->fmt == DRM_FORMAT_NV12 ? sy / 2 : sy;
        const uint8_t *uv = b->map + b->uv_off + (size_t)cy * b->pitch;
        for (int i = 0; i < dw; i++) {
            const uint8_t *c = uv + (xm[i] & ~1);
            d[i] = yuv_px(k, s[xm[i]], c[0], c[1]);
        }
        break;
    }
    case DRM_FORMAT_XRGB8888:
        for (int i = 0; i < dw; i++)
            d[i] = ((const uint32_t *)s)[xm[i]];
        break;
    case DRM_FORMAT_XBGR8888:
        for (int i = 0; i < dw; i++) {
            const uint8_t *p = s + (size_t)xm[i] * 4;
            d[i] = (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
        }
        break;
    default:
        memset(d, 0, (size_t)dw * 4);
    }
}

/* The screen buffer not on screen, b drawn into it in aspect ar (0 = fill), black around it; NULL if
 * there is no memory for screen buffers. Main thread, with no commit in flight: the other screen
 * buffer is the one on screen. */
struct buf *soft_frame(struct output *o, const struct buf *b, double ar)
{
    if (!b->map || b->w < 1 || b->h < 1 || o->W > MAX_W)
        return NULL;
    struct buf *s = &o->scr[o->scr_next];
    if (s->w != o->W || s->h != o->H) {
        soft_free(o);
        s = &o->scr[o->scr_next];
        for (int i = 0; i < 2; i++)
            if (!buf_create(o->W, o->H, DRM_FORMAT_XRGB8888, &o->scr[i])) {
                soft_free(o);
                return NULL;
            }
    }
    int dx, dy, dw, dh;
    fit_rect(o, ar, &dx, &dy, &dw, &dh);
    int xm[MAX_W];
    for (int i = 0; i < dw; i++)
        xm[i] = (int)((int64_t)i * b->w / dw);
    for (int y = 0; y < o->H; y++) {
        uint32_t *d = (uint32_t *)(s->map + (size_t)y * s->pitch);
        if (y < dy || y >= dy + dh) {
            memset(d, 0, (size_t)o->W * 4);
            continue;
        }
        memset(d, 0, (size_t)dx * 4);
        row(b, (int)((int64_t)(y - dy) * b->h / dh), xm, dw, d + dx);
        memset(d + dx + dw, 0, (size_t)(o->W - dx - dw) * 4);
    }
    return s;
}

/* The screen buffer just committed is on screen next: draw into the other one. */
void soft_shown(struct output *o)
{
    o->scr_next ^= 1;
}

void soft_free(struct output *o)
{
    for (int i = 0; i < 2; i++)
        buf_destroy(&o->scr[i]);
    o->scr_next = 0;
}
