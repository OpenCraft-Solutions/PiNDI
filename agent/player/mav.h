/* The mixer's program/preview thread (mix_av.c): its state, and the steps its loop takes (mav_*.c). */
#ifndef PLAYER_MAV_H
#define PLAYER_MAV_H

#include "common.h"
#include "mix_rx.h"
#include "output.h"

struct ndi_out;

#define MAV_FSZ ((size_t)1920 * 1080 * 2) /* a 1080p UYVY picture */

struct mav {
    /* The program and preview displays, and both (A). */
    struct output *P[MAX_OUT], *V[MAX_OUT], *A[MAX_OUT];
    int np, nv, na;
    struct ndi_out *NP, *NV; /* the NDI outputs PROGRAM and PREVIEW, if on */
    bool nout_on;
    bool mv_on;   /* the multiview's large views are made here (mix_ndi_video) */
    bool uniform; /* frames made UYVY (the plane takes it), else 32-bit */
    uint8_t *ubuf;
    /* The crossfade (only where frames are made uniform): the old and the new program as UYVY, and their mix. */
    uint8_t *fa, *fb, *fo;
    bool can_fade, fading;
    int fade_from, fade_k; /* the old program's receiver and source while fading */
    uint64_t fade_t0, fade_post, prev_due, prog_due; /* rate_due */
    NDIlib_video_frame_v2_t black; /* Blank: a black frame on the program outputs, in their format */
    bool shown_blank;
    /* FREEZE: the program's picture when it was frozen (for PROGRAM's NDI output, which lays the overlay over it). */
    bool shown_frozen, fz_ok;
    uint8_t *fz, *fzc;
    bool publish_sources;
    int stats_ms;

    struct mix_rx rx[2];
    NDIlib_find_instance_t find;
    uint64_t find_created, last_list, last_sources, last_stats, last_found;
    uint64_t prog_since, prev_since;
    int shown_slot, shown_k; /* the receiver and source on the program outputs */
    int shown_vk;            /* the source on the preview outputs */
    bool prog_splash, prev_splash; /* those outputs show their splash (source lost) */
    /* Once something was on air, the program outputs never show their splash: a source that stops sending stays
     * on its last picture (prog_hold), a cut to one with none yet is black until its first. */
    bool prog_shown, prog_hold;

    /* The overlay for the NDI outputs PROGRAM and PREVIEW (and the multiview's views of them), in full (on the
     * program displays it has a plane of its own): its newest picture as UYVY and alpha, laid over each program
     * picture while the overlay is on. */
    bool want_orx;
    struct mix_rx orx;
    uint8_t *oy, *oa;
    bool ohas, o_noalpha_logged, ndi_ovl;
    uint64_t np_seen, o_conv; /* PROGRAM last had a receiver; the overlay last converted */
    unsigned o_seq;           /* mix.ovl_seq as last taken */

    uint64_t behind_check, behind_at;   /* the Pi behind: last checked, last seen */
    NDIlib_recv_instance_t behind_recv; /* whose counters behind_tot and behind_drop are */
    long long behind_tot, behind_drop;

    /* This pass of the loop. */
    int want_p, want_v;
    bool blank, fade_req, ovl_on, frozen;
    bool np_live;  /* something receives NDI PROGRAM or PREVIEW */
    bool orx_need; /* the overlay is needed for them */
    bool shared;   /* from the program display's overlay receiver */
    const uint8_t *noy, *noa; /* the overlay over PROGRAM's NDI pictures, if shown */
    int ip, iv;               /* the program's and the preview's receiver (-1: none) */
    struct mix_rx *vr;        /* the preview outputs' receiver */
};

/* mav_setup.c */
bool mav_init(struct mav *s);
void mav_cleanup(struct mav *s);

/* mav_idle.c */
void mav_read(struct mav *s, uint64_t now);
bool mav_usable(struct mav *s);
void mav_idle(struct mav *s, uint64_t now);
bool mav_ensure_finder(struct mav *s, uint64_t now);

/* mav_assign.c */
void mav_assign(struct mav *s);
void mav_preview(struct mav *s, uint64_t now);
void mav_tally(struct mav *s);

/* mav_program.c */
void mav_show(struct mav *s, bool prog, const NDIlib_video_frame_v2_t *v, uint64_t us, bool force, uint64_t now);
void mav_program(struct mav *s, uint64_t now);

/* mav_connect.c */
bool mav_connect(struct mav *s, uint64_t now);

/* mav_capture.c */
void mav_capture(struct mav *s, uint64_t *now);

/* mav_fade.c */
void mav_fade(struct mav *s, uint64_t now);

/* mav_overlay.c */
void mav_overlay(struct mav *s, uint64_t now);

/* mav_health.c */
void mav_lost(struct mav *s, uint64_t now);
void mav_status(struct mav *s, uint64_t now);
void mav_behind(struct mav *s, uint64_t now);
void mav_stats(struct mav *s, uint64_t now);

#endif
