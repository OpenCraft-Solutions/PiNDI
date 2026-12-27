/* Deflicker: evening out LED flicker in the picture. */
#ifndef SENDER_DEFLICKER_H
#define SENDER_DEFLICKER_H

#include "common.h"

struct mode;

/* ------------------------------------------------------------------ deflicker */

/* PINDI_IN<n>_DEFLICKER: LED lights on mains power flicker at 120 Hz (some at 60 Hz; 100/50 Hz on
 * 50 Hz power). A camera whose shutter doesn't take in whole flicker cycles catches them brighter in
 * one frame than the next, and when its frame rate is close to the flicker's the brightness rises and
 * falls slowly: a strobe. That is in the picture the camera sends; the cure is its shutter (1/60 s or
 * 1/120 s on 60 Hz power, see PINDI_IN<n>_SHUTTER for USB cameras). This evens it out afterwards: the
 * picture is divided into blocks, and each block's brightness is pulled toward its own average over the
 * last frames. A block that stays further from its average than the strength's limit (someone walked
 * in, the lights were changed) starts its average again from the new picture, so real changes aren't
 * held back. Deep flicker (small lights on a controller of their own, nearly off between flashes)
 * goes past the normal limit at every frame: the stronger settings allow more, and start again only
 * when the change lasts (flicker goes back, a real change stays). The gains go
 * smoothly from block to block, so no block edges show. The workers decode in parallel; the averages
 * are updated in frame order (df_turn, a few microseconds), then each worker applies its frame's gains. */
#define DF_GX 32          /* blocks across */
#define DF_GY 18          /* blocks down */
#define DF_NB (DF_GX * DF_GY)
#define DF_MAXWIN 192     /* frames averaged at most (3 s at 60 fps) */
#define DF_MAXW 4096      /* widest picture */

/* PINDI_IN<n>_DEFLICKER_STRENGTH: normal, strong, max. */
struct df_strength {
    const char *name;
    float limit;    /* a block further than this from its average (share of it) ... */
    int persist_ms; /* ... for this long, on the same side, changed for real */
    float gmin, gmax; /* the most a block is darkened and brightened */
};
extern const struct df_strength df_strengths[];

struct deflicker {
    int win;                         /* frames averaged */
    int persist;                     /* frames a block stays past the limit before it starts again */
    float limit, gmin, gmax;         /* from the strength */
    int8_t over[DF_NB];              /* frames in a row past the limit: + above, - below its average */
    int pos;                         /* where the next frame goes in hist */
    int64_t last_time;               /* capture time of the last frame counted (100 ns) */
    uint16_t cnt[DF_NB];             /* frames in each block's average (<= win) */
    uint32_t sum[DF_NB];
    uint16_t hist[DF_MAXWIN][DF_NB]; /* each block's brightness in the last win frames (1/16 steps) */
    uint8_t xi[DF_MAXW / 2];         /* for each pair of pixels across: the block centre left of it */
    uint16_t xw[DF_MAXW / 2];        /* ... and how far towards the next one (/256) */
    float peak;                      /* largest correction since the last status (pipeline lock) */
    int frames;                      /* frames evened out since the last status (pipeline lock) */
};

struct deflicker *df_new(const struct mode *m, int window_ms, int strength);
void df_stats(const uint8_t *y, int step, size_t stride, int w, int h, uint16_t *mean);
void df_apply(const struct deflicker *d, const uint16_t *g, int w, int h, uint8_t *y, uint8_t *u, uint8_t *v,
                     bool c420, uint8_t *packed, size_t pstride);

#endif
