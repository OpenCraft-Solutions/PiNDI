/* The multiview thread (multiview.c): its state, and the steps its loop takes (mv_setup, mv_receive, mv_frames,
 * mv_draw). */
#ifndef PLAYER_MV_STATE_H
#define PLAYER_MV_STATE_H

#include "common.h"
#include "mix_state.h"
#include "multiview.h"
#include "output.h"

#include <ft2build.h>
#include FT_FREETYPE_H

#define MV_VIEWS (2 + MIX_SRC) /* 0: preview, 1: program, 2..: source 1.. */

struct ndi_out;

/* A low-bandwidth receiver per source. */
struct mv_rx {
    NDIlib_recv_instance_t recv;
    char src[256];
    NDIlib_video_frame_v2_t last; /* the newest picture, held until the next (when held) */
    bool held, new_tile;          /* new_tile: not yet in its small view */
    bool got;
    uint64_t start, alive, frame;
    int tally; /* -1: not told yet */
    int lvl;   /* MS_* as published */
    char unreach[64]; /* connecting to an address this device can't reach (mix_unreachable): that address */
};

struct mv {
    struct output *M[MAX_OUT]; /* the multiview displays */
    int nm;
    struct ndi_out *NM; /* the NDI output MULTIVIEW, if on */
    uint8_t *cv;        /* the canvas */
    uint8_t *lk;        /* it, under a mask with a padlock (NULL: never locked) */
    struct mv_view vw[MV_VIEWS];
    FT_Library lib;
    FT_Face face;
    bool publish_sources;
    struct mv_rx rx[MIX_SRC];
    unsigned big_seq[2]; /* mix.big_seq as last taken */
    NDIlib_find_instance_t find;
    uint64_t find_created, last_list, last_sources, next_tick, next_tiles, last_post, last_found;
    uint64_t vbl_tick;  /* the last tick on the screen's refreshes (mv_tick_at), monotonic us */
    uint64_t vbl_commit; /* the commit vbl_phase was last set from */
    double vbl_phase;    /* when the ticks come within a refresh, us */
    bool was_usable;

    /* This pass of the loop. */
    int prog, prev;
    bool locked; /* the controls are: shown under a mask (lk) */
    bool blank, ovl, frozen;
    bool on_ovl[MIX_SRC]; /* sources on air as the overlay (the same stream also set up as a source) */
};

/* mv_setup.c */
bool mv_init(struct mv *s);
void mv_cleanup(struct mv *s);
void mv_rx_close(struct mv_rx *r);

/* mv_receive.c */
bool mv_usable(struct mv *s);
void mv_idle(struct mv *s, uint64_t now);
bool mv_ensure_finder(struct mv *s, uint64_t now);
bool mv_connect(struct mv *s, uint64_t now);

/* mv_frames.c */
void mv_receive(struct mv *s, uint64_t now);

/* mv_draw.c */
void mv_take_pictures(struct mv *s, uint64_t now);
void mv_draw(struct mv *s, uint64_t now);

#endif
