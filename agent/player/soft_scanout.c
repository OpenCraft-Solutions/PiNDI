/* Software scanout, for displays that can only show RGB at the screen's size (such as a server's
 * onboard graphics): each picture is converted, scaled and letterboxed into a screen-size RGB buffer
 * here, which is what goes on the screen. The rows are shared out among helper threads. */
#include "soft_scanout.h"
#include "buffer.h"
#include "output.h"
#include "plane.h"

#include <drm_fourcc.h>

#define MAX_W 8192
#define MAX_HELPERS 3

/* Limited-range YCbCr -> XRGB8888 (B, G, R, X in memory). HD (720 lines and up) uses the BT.709
 * colours, SD BT.601, as on a display's own video planes. Per value tables (x 256), and a clamp table
 * indexed by the result >> 8. */
struct coef { int rv, gu, gv, bu; };
static const struct coef C601 = { 409, 100, 208, 516 }, C709 = { 459, 55, 136, 541 };
struct ytab { int y[256], rv[256], gu[256], gv[256], bu[256]; };
static struct ytab T601, T709;
#define CLIP_OFF 384
static uint8_t clip[1024];

static void tables_init(void)
{
    for (int i = 0; i < 1024; i++)
        clip[i] = i < CLIP_OFF ? 0 : i - CLIP_OFF > 255 ? 255 : (uint8_t)(i - CLIP_OFF);
    struct ytab *t[2] = { &T601, &T709 };
    const struct coef *k[2] = { &C601, &C709 };
    for (int n = 0; n < 2; n++)
        for (int i = 0; i < 256; i++) {
            t[n]->y[i] = 298 * (i - 16) + 128;
            t[n]->rv[i] = k[n]->rv * (i - 128);
            t[n]->gu[i] = -k[n]->gu * (i - 128);
            t[n]->gv[i] = -k[n]->gv * (i - 128);
            t[n]->bu[i] = k[n]->bu * (i - 128);
        }
}

static inline uint32_t yuv_px(const struct ytab *t, int y, int u, int v)
{
    int c = t->y[y];
    return (uint32_t)clip[((c + t->rv[v]) >> 8) + CLIP_OFF] << 16 |
           (uint32_t)clip[((c + t->gu[u] + t->gv[v]) >> 8) + CLIP_OFF] << 8 | clip[((c + t->bu[u]) >> 8) + CLIP_OFF];
}

/* One screen row (dw pixels) from source row sy of b, nearest neighbour: xm[i] = source x. */
static void row(const struct buf *b, int sy, const int *xm, int dw, uint32_t *d)
{
    const struct ytab *t = b->h >= 720 ? &T709 : &T601;
    const uint8_t *s = b->map + (size_t)sy * b->pitch;
    switch (b->fmt) {
    case DRM_FORMAT_UYVY:
        if (dw == b->w) { /* 1:1, the common case: one chroma pair for two pixels */
            for (int i = 0; i + 1 < dw; i += 2) {
                const uint8_t *p = s + i * 2;
                d[i] = yuv_px(t, p[1], p[0], p[2]);
                d[i + 1] = yuv_px(t, p[3], p[0], p[2]);
            }
            break;
        }
        for (int i = 0; i < dw; i++) {
            const uint8_t *p = s + (xm[i] & ~1) * 2;
            d[i] = yuv_px(t, p[1 + (xm[i] & 1) * 2], p[0], p[2]);
        }
        break;
    case DRM_FORMAT_NV16:
    case DRM_FORMAT_NV12: {
        int cy = b->fmt == DRM_FORMAT_NV12 ? sy / 2 : sy;
        const uint8_t *uv = b->map + b->uv_off + (size_t)cy * b->pitch;
        for (int i = 0; i < dw; i++) {
            const uint8_t *c = uv + (xm[i] & ~1);
            d[i] = yuv_px(t, s[xm[i]], c[0], c[1]);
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

/* One picture to draw: source, screen buffer, where on it; the overlay (ARGB8888, straight alpha) over it, if
 * any, and where. */
struct job {
    const struct buf *b;
    struct buf *s;
    int W, H, dx, dy, dw, dh;
    int xm[MAX_W];
    const struct buf *ov;
    int ox, oy, ow, oh;
    int oxm[MAX_W];
};

/* The overlay's row sy over screen row d (ow pixels from x ox), nearest neighbour. */
static void blend_row(const struct job *j, int sy, uint32_t *d)
{
    const uint32_t *s = (const uint32_t *)(j->ov->map + (size_t)sy * j->ov->pitch);
    for (int i = 0; i < j->ow; i++) {
        uint32_t p = s[j->oxm[i]];
        unsigned a = p >> 24;
        if (!a)
            continue;
        if (a == 255) {
            d[j->ox + i] = p & 0xffffff;
            continue;
        }
        uint32_t q = d[j->ox + i];
        unsigned na = 255 - a;
        unsigned r = (((p >> 16) & 255) * a + ((q >> 16) & 255) * na + 127) / 255;
        unsigned g = (((p >> 8) & 255) * a + ((q >> 8) & 255) * na + 127) / 255;
        unsigned b = ((p & 255) * a + (q & 255) * na + 127) / 255;
        d[j->ox + i] = r << 16 | g << 8 | b;
    }
}

/* Rows [y0, y1) of the screen. Each row is drawn in ordinary memory and then copied over whole: display buffers
 * are often uncached for the CPU (graphics card memory), where pixel-by-pixel writes cost many times more. */
static void draw_rows(const struct job *j, int y0, int y1)
{
    uint32_t line[MAX_W];
    for (int y = y0; y < y1; y++) {
        uint8_t *d = j->s->map + (size_t)y * j->s->pitch;
        bool in_ov = j->ov && y >= j->oy && y < j->oy + j->oh;
        if ((y < j->dy || y >= j->dy + j->dh) && !in_ov) {
            memset(d, 0, (size_t)j->W * 4);
            continue;
        }
        if (y < j->dy || y >= j->dy + j->dh) {
            memset(line, 0, (size_t)j->W * 4);
        } else {
            memset(line, 0, (size_t)j->dx * 4);
            row(j->b, (int)((int64_t)(y - j->dy) * j->b->h / j->dh), j->xm, j->dw, line + j->dx);
            memset(line + j->dx + j->dw, 0, (size_t)(j->W - j->dx - j->dw) * 4);
        }
        if (in_ov)
            blend_row(j, (int)((int64_t)(y - j->oy) * j->ov->h / j->oh), line);
        memcpy(d, line, (size_t)j->W * 4);
    }
}

/* Helper threads (the main thread draws a band too). Only the main thread hands out work. */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t go, done;
    const struct job *job;
    unsigned gen;
    int helpers, left;
} pool = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, 0, 0, 0 };

static void band(const struct job *j, int k, int n)
{
    draw_rows(j, j->H * k / n, j->H * (k + 1) / n);
}

static void *helper(void *arg)
{
    int k = (int)(intptr_t)arg;
    unsigned seen = 0;
    pthread_mutex_lock(&pool.mu);
    for (;;) {
        while (pool.gen == seen)
            pthread_cond_wait(&pool.go, &pool.mu);
        seen = pool.gen;
        const struct job *j = pool.job;
        int n = pool.helpers + 1;
        pthread_mutex_unlock(&pool.mu);
        band(j, k, n);
        pthread_mutex_lock(&pool.mu);
        if (--pool.left == 0)
            pthread_cond_signal(&pool.done);
    }
    return NULL;
}

static void pool_start(void)
{
    tables_init();
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int want = cpus > 1 ? (int)(cpus - 1 < MAX_HELPERS ? cpus - 1 : MAX_HELPERS) : 0;
    for (int k = 1; k <= want; k++) {
        pthread_t t;
        if (pthread_create(&t, NULL, helper, (void *)(intptr_t)k))
            break;
        pthread_detach(t);
        pool.helpers++;
    }
}

static void draw(const struct job *j)
{
    pthread_mutex_lock(&pool.mu);
    pool.job = j;
    pool.left = pool.helpers;
    pool.gen++;
    pthread_cond_broadcast(&pool.go);
    pthread_mutex_unlock(&pool.mu);
    band(j, 0, pool.helpers + 1);
    pthread_mutex_lock(&pool.mu);
    while (pool.left > 0)
        pthread_cond_wait(&pool.done, &pool.mu);
    pthread_mutex_unlock(&pool.mu);
}

/* The screen buffer not on screen, b drawn into it in aspect ar (0 = fill), black around it, and the overlay ov
 * (NULL: none) over it in aspect ov_ar; NULL if there is no memory for screen buffers. Main thread, with no commit
 * in flight: the other screen buffer is the one on screen. */
struct buf *soft_frame(struct output *o, const struct buf *b, double ar, const struct buf *ov, double ov_ar)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    static struct job j;
    pthread_once(&once, pool_start);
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
    j.b = b;
    j.s = s;
    j.W = o->W;
    j.H = o->H;
    fit_rect(o, ar, &j.dx, &j.dy, &j.dw, &j.dh);
    for (int i = 0; i < j.dw; i++)
        j.xm[i] = (int)((int64_t)i * b->w / j.dw);
    j.ov = ov && ov->map && ov->w > 0 && ov->h > 0 && ov->fmt == DRM_FORMAT_ARGB8888 ? ov : NULL;
    if (j.ov) {
        fit_rect(o, ov_ar, &j.ox, &j.oy, &j.ow, &j.oh);
        for (int i = 0; i < j.ow; i++)
            j.oxm[i] = (int)((int64_t)i * ov->w / j.ow);
    }
    draw(&j);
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
