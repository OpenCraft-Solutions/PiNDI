/* The multiview: its thread and views. */
#ifndef PLAYER_MULTIVIEW_H
#define PLAYER_MULTIVIEW_H

#include "common.h"

/* ---- multiview
 *
 * A 1920x1080 UYVY picture, made here and handed to the multiview outputs like a received frame (their plane
 * scales it to the display): PREVIEW (left) and PROGRAM (right) large on top, the MIX_SRC sources in two rows of
 * five below. Every source's low-bandwidth stream (typically 640x360) is scaled into its tile, and into a large
 * view when it is on preview or program. Borders: red program, green preview. Labels have their own FreeType
 * library and face: the main thread's are not shared. */

#define MV_W 1920
#define MV_H 1080
#define MV_FPS 30

enum { MV_Y_BLACK = 16, MV_Y_EMPTY = 28 }; /* video range */

struct mv_text {
    char s[160];
    int px, w, h, base;
    uint8_t *a; /* w x h coverage */
};

struct mv_view {
    int x, y, w, h;
    uint8_t *px;     /* its picture, UYVY w x h (the canvas gets it with the labels and border over it) */
    int k;           /* the source shown (large views: the preview or program; tiles: their own) */
    bool has;        /* px holds a picture of source k */
    bool dirty;      /* px changed since it was put on the canvas */
    char sig[256];   /* what is drawn over it: redrawn when it changes */
    struct mv_text label, note;
};

void *mix_mv_thread(void *arg);

#endif
