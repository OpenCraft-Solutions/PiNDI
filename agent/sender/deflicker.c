/* Deflicker: evening out LED flicker in the picture. */
#include "deflicker.h"
#include "capture_mode.h"

const struct df_strength df_strengths[] = {
    { "normal", 0.35f, 0, 0.6f, 1.7f },
    { "strong", 0.5f, 150, 0.5f, 2.0f },
    { "max", 0.75f, 300, 0.4f, 2.5f },
};

/* window_ms: how long a stretch of frames each block's brightness is averaged over. */
struct deflicker *df_new(const struct mode *m, int window_ms, int strength)
{
    if (window_ms <= 0 || m->w < DF_GX * 4 || m->h < DF_GY * 4 || m->w > DF_MAXW)
        return NULL;
    struct deflicker *d = calloc(1, sizeof *d);
    if (!d)
        return NULL;
    double fps = (double)m->den / m->num;
    d->win = (int)lround(fps * window_ms / 1000.0);
    d->win = d->win < 3 ? 3 : d->win > DF_MAXWIN ? DF_MAXWIN : d->win;
    const struct df_strength *st = &df_strengths[strength];
    d->limit = st->limit;
    d->gmin = st->gmin;
    d->gmax = st->gmax;
    d->persist = (int)lround(fps * st->persist_ms / 1000.0);
    d->persist = d->persist < 1 ? 1 : d->persist > 100 ? 100 : d->persist;
    for (int k = 0; k < m->w / 2; k++) {
        double fx = (2 * k + 1.0) * DF_GX / m->w - 0.5; /* the pair's centre, in block units */
        int b = fx <= 0 ? 0 : (int)fx;
        int t = fx <= 0 ? 0 : (int)lround((fx - b) * 256);
        if (b >= DF_GX - 1) { /* right of the last centre */
            b = DF_GX - 2;
            t = 256;
        }
        d->xi[k] = (uint8_t)b;
        d->xw[k] = (uint16_t)t;
    }
    return d;
}

/* Each block's mean brightness above black, in 1/16 steps, from every other pixel of every other row.
 * step: bytes from one pixel's luma to the next (1 planar, 2 packed). */
void df_stats(const uint8_t *y, int step, size_t stride, int w, int h, uint16_t *mean)
{
    uint32_t acc[DF_NB] = { 0 }, n[DF_NB] = { 0 };
    int x0[DF_GX + 1];
    for (int bx = 0; bx <= DF_GX; bx++)
        x0[bx] = bx * w / DF_GX;
    for (int row = 0; row < h; row += 2) {
        const uint8_t *p = y + (size_t)row * stride;
        int b0 = row * DF_GY / h * DF_GX;
        for (int bx = 0; bx < DF_GX; bx++) {
            uint32_t s = 0, c = 0;
            for (int x = x0[bx]; x < x0[bx + 1]; x += 2, c++)
                s += p[(size_t)x * step];
            acc[b0 + bx] += s;
            n[b0 + bx] += c;
        }
    }
    for (int b = 0; b < DF_NB; b++) {
        uint32_t v = n[b] ? (acc[b] * 16 + n[b] / 2) / n[b] : 0;
        mean[b] = (uint16_t)(v > 16 * 16 ? v - 16 * 16 : 0);
    }
}

static inline uint8_t df_luma(int v, int g)
{
    v = 16 + (((v - 16) * g + 128) >> 8);
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

static inline uint8_t df_chroma(int v, int g)
{
    v = 128 + (((v - 128) * g + 128) >> 8);
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* Apply the block gains g (/256) to a picture: planar (y, u, v; chroma 4:2:0 or 4:2:2) and/or packed
 * UYVY. Each pair of pixels gets one gain (as its chroma), interpolated between the block centres. */
void df_apply(const struct deflicker *d, const uint16_t *g, int w, int h, uint8_t *y, uint8_t *u, uint8_t *v,
                     bool c420, uint8_t *packed, size_t pstride)
{
    uint16_t pg[DF_MAXW / 2];
    int pairs = w / 2;
    for (int r = 0; r < h; r += 2) {
        float fy = (r + 1.0f) * DF_GY / h - 0.5f; /* the row pair's centre, in block units */
        int y0 = fy <= 0 ? 0 : (int)fy, y1 = y0 + 1 < DF_GY ? y0 + 1 : DF_GY - 1;
        int ty = fy <= 0 ? 0 : (int)((fy - y0) * 256);
        int rg[DF_GX];
        for (int bx = 0; bx < DF_GX; bx++)
            rg[bx] = (g[y0 * DF_GX + bx] * (256 - ty) + g[y1 * DF_GX + bx] * ty) >> 8;
        for (int k = 0; k < pairs; k++) {
            int b = d->xi[k], t = d->xw[k];
            pg[k] = (uint16_t)((rg[b] * (256 - t) + rg[b + 1] * t) >> 8);
        }
        for (int rr = r; rr < r + 2 && rr < h; rr++) {
            if (y) {
                uint8_t *p = y + (size_t)rr * w;
                for (int k = 0; k < pairs; k++) {
                    p[2 * k] = df_luma(p[2 * k], pg[k]);
                    p[2 * k + 1] = df_luma(p[2 * k + 1], pg[k]);
                }
            }
            if (u && (!c420 || rr == r)) {
                size_t off = (size_t)(c420 ? rr / 2 : rr) * pairs;
                uint8_t *pu = u + off, *pv = v + off;
                for (int k = 0; k < pairs; k++) {
                    pu[k] = df_chroma(pu[k], pg[k]);
                    pv[k] = df_chroma(pv[k], pg[k]);
                }
            }
            if (packed) {
                uint8_t *p = packed + (size_t)rr * pstride;
                for (int k = 0; k < pairs; k++, p += 4) {
                    p[0] = df_chroma(p[0], pg[k]);
                    p[1] = df_luma(p[1], pg[k]);
                    p[2] = df_chroma(p[2], pg[k]);
                    p[3] = df_luma(p[3], pg[k]);
                }
            }
        }
    }
}
