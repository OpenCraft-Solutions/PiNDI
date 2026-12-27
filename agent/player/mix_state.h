/* The mixer's state: what is on program and preview, saved and published. */
#ifndef PLAYER_MIX_STATE_H
#define PLAYER_MIX_STATE_H

#include "common.h"

#include "ndi_out.h"

#define MIX_SRC 10

extern const char *const mix_role_names[];

/* What is known of a source, worst to best: the highest of the two threads' views is published. */
enum { MS_NOTFOUND, MS_VISIBLE, MS_CONNECTING, MS_NOVIDEO, MS_LIVE };

struct mixer {
    bool on;      /* mixer mode, with at least one source and one output that has a role */
    struct { bool set; char stream[160], ip[64], label[64]; } src[MIX_SRC];
    char ovl[160], ovl_ip[64];
    pthread_t av_thr, mv_thr, deck_thr, keys_thr;
    struct ndi_out ndi[3]; /* the NDI outputs: PROGRAM, PREVIEW, MULTIVIEW */
    bool av_started, mv_started, deck_started, keys_started;
    pthread_mutex_t lock;
    /* lock: */
    int program, preview; /* 1-based source numbers */
    bool overlay;
    bool blank;           /* program black and silent (the overlay off with it) */
    bool freeze;          /* program picture held (the sound goes on); a new program or BLANK ends it */
    unsigned trans;       /* the web UI's transition number, as last read: a new one asks for a crossfade */
    bool fade_req;        /* the last change of program is to crossfade (taken by mix_av_thread) */
    int fade_ms;          /* the crossfade's length (PINDI_MIXER_FADE_MS) */
    int preview_fps;      /* the preview outputs and NDI PREVIEW: at most this many pictures a second (0: all) */
    int thumb_fps;        /* the multiview's small views: pictures a second (its large ones: MV_FPS) */
    int program_fps;      /* the program outputs and NDI PROGRAM: at most this many pictures a second (0: all) */
    uint64_t ctl_mtime, ctl_ino; /* CTL_DIR/mixer as last read (written by rename: a new inode each time) */
    int lvl_av[MIX_SRC], lvl_mv[MIX_SRC]; /* MS_*: what each thread sees of each source */
    bool visible[MIX_SRC];
    bool fields[MIX_SRC]; /* sources that sent fields (interlaced): received as whole frames (atomic) */
    char vid[MIX_SRC][48];
    char published[1024];
    /* The overlay for NDI PROGRAM from the program display's overlay receiver (mix_ovl_out), where there is one:
     * the stream received in full once, not twice. ovl_lock: */
    pthread_mutex_t ovl_lock;
    uint8_t *ovl_y, *ovl_a; /* its newest picture, as mv_ovl_take makes it */
    bool ovl_has;           /* there is one (with alpha) */
    unsigned ovl_seq;       /* a new one in them (atomic) */
    bool ovl_want;          /* NDI PROGRAM wants it: received, the overlay on (atomic) */
    bool locked;            /* the keyboard's lock key: the keyboard and the keypad do nothing (atomic; mix_keys.c) */
    bool behind;            /* the Pi can't keep up: the operator's pictures slowed down (atomic; mix_behind) */
    /* The multiview's large views, made from the very pictures of NDI PREVIEW (0) and PROGRAM (1) by mix_ndi_video
     * (made the same way while NDI doesn't send them): what the multiview shows is what those send. big_lock: */
    /* Each picture of the program and the preview is made once, the overlay in it, and that one goes to their
     * screens, NDI and the multiview (PINDI_MIXER_COMPOSE; on a PC). Otherwise (a Pi) the screens get the source's
     * picture and lay the overlay over it on a display plane, which costs the CPU nothing. */
    bool composed;
    bool big_on;            /* there is a multiview (set before the threads start) */
    pthread_mutex_t big_lock;
    uint8_t *big[2];        /* MIX_BIG_W x MIX_BIG_H UYVY */
    unsigned big_seq[2];    /* a new picture in big[i] (atomic) */
};
extern struct mixer mix;

const char *mix_label(int k);
bool mix_locked(void);
void mix_overlay_apply(bool on);
void mix_set(int p, int v, int overlay, int blank, int freeze, bool fade);
void mix_poll(void);
void mix_restore(void);
void mix_publish(void);

#endif
