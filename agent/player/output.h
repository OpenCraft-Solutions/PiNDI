/* A display output and all of its state; the table of outputs. */
#ifndef PLAYER_OUTPUT_H
#define PLAYER_OUTPUT_H

#include "common.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <alsa/asoundlib.h>

#include "buffer.h"
#include "forward.h"
#include "image.h"

/* ------------------------------------------------------------------ outputs */

enum { B_NONE = -1, B_FREE, B_WRITING, B_READY, B_QUEUED, B_SCANOUT };
enum { P_NONE, P_SPLASH, P_VIDEO, P_EXT, P_OVERLAY }; /* P_OVERLAY: only the overlay plane changes */
#define OV_NBUF 3 /* overlay pictures: on screen, queued with a commit, being written / ready */

/* What an output shows in mixer mode (its mix_role). */
enum { MIX_NONE, MIX_PROGRAM, MIX_PREVIEW, MIX_MULTIVIEW };

struct output {
    int n; /* 1-based, as shown in the web UI */
    char conn_name[32];
    uint32_t conn_id, crtc_id, plane_id;
    bool has_uyvy, has_nv16, has_nv12;
    /* Software scanout (soft_scanout.c): the display can't show video formats or scale, so pictures are
     * drawn into screen-size RGB buffers on the CPU (scr), or by a graphics card that can (gscr; gpu_scanout.c).
     * Video buffers are then plain memory. scr_gpu: the picture last drawn is in gscr. */
    bool sw;
    struct buf scr[2];
    int scr_next;
    struct buf gscr[2];
    int gscr_next;
    bool scr_gpu;
    /* No overlay plane on a software screen: the overlay is drawn into its screen buffers too (ov_soft), over the
     * video picture last drawn (soft_vid, in aspect soft_ar; NULL on the splash), which is still on screen. */
    bool ov_soft;
    const struct buf *soft_vid;
    double soft_ar;
    struct { uint32_t fb, crtc, sx, sy, sw, sh, cx, cy, cw, ch, rot, enc; } pp;
    uint64_t enc_601, enc_709; /* COLOR_ENCODING values (pp.enc 0: not supported) */
    uint32_t p_mode, p_active, p_conn_crtc;

    /* Main thread only. */
    bool connected, active;
    drmModeModeInfo mode;
    uint32_t mode_blob;
    int W, H;
    struct buf splash;
    uint32_t *base, *comp;
    char shown_ip[64], shown_msg[192];
    bool identify, restore_video; /* web UI "Identify": big text on the splash, video held back */
    char ident[256];              /* its lines, '\n' separated */
    int last_video;               /* buffer last on screen, to put back after identifying */
    int pending; /* P_*: a commit is in flight */
    uint64_t rotation;
    bool rot_logged, commit_logged, mode_failed;
    uint64_t enable_retry_at;
    uint64_t splash_since; /* splash on screen since (0 = video) */
    bool standby;          /* display switched off after standby_min without video */
    bool power_off;        /* turned off from the web interface or the API (CTL_DIR/out<n>.power): stays off */
    bool power_sent;       /* power_off has been carried out (CEC standby sent) */

    /* Shared with the receiver thread (lock). */
    pthread_mutex_t lock;
    bool usable; /* display up: the receiver may post frames */
    struct buf vid[NBUF];
    int vstate[NBUF];
    double vaspect[NBUF];
    int64_t vsent[NBUF];  /* when the frame was captured (or sent), 100 ns UTC, or INT64_MAX: frame_pts() */
    uint64_t vrecv[NBUF]; /* when this Pi got the frame from NDI, monotonic us */
    int pw, ph;
    uint32_t pfmt; /* format of the current buffer pool */
    int ww, wh;
    uint32_t wfmt; /* format the receiver needs */
    bool want_realloc, want_splash, on_splash;
    int ready, ready2, queued, scanout; /* ready, ready2: the next frames to show, oldest first */
    int backlog;          /* refreshes in a row that found two frames waiting (lock) */
    char splash_msg[192]; /* what the receiver is doing, shown on the splash */
    bool thumb_reading;   /* the preview thread is reading a buffer: don't free any */
    bool cant_display;    /* no buffers for the current frame size (pw x ph) */
    bool wake_request;    /* receiver: our stream is there, turn the display back on */
    const char *probe_codec; /* codec_name() the format check found for probe_src (lock) */
    char probe_src[256];
    bool probing;            /* a format check is running (lock) */
    uint64_t probe_ms;       /* when the last one started (lock) */

    /* Configuration. */
    bool disabled; /* PINDI_OUT<n>_ENABLED=0: no NDI, HDMI signal off (e.g. encoder-only units) */
    int mix_role;  /* MIX_*: what this output shows in mixer mode (PINDI_OUT<n>_MIXER); MIX_NONE: its own stream */
    char target[160], alt[160], source_ip[64];
    char backup[160]; /* PINDI_OUT<n>_BACKUP_STREAM: played while the main stream is unavailable */
    uint64_t source_stale; /* out<n>.source's time stamp at start: a switch from before then is ignored */
    const char *rot_s, *mirror_s;
    const char *audio_s; /* PINDI_OUT<n>_AUDIO: hdmi, analog or off */
    int audio_delay_ms;  /* PINDI_OUT<n>_AUDIO_DELAY_MS: audio buffer = lip-sync delay */
    bool pacing;         /* PINDI_OUT<n>_PACING=smooth (experimental): frames on screen at an even cadence */
    bool low_delay;      /* PINDI_OUT<n>_LOW_DELAY=1: in the room with the performers - Full NDI and fast pacing,
                            whatever the other settings say */
    int standby_min;     /* PINDI_OUT<n>_STANDBY_MIN: display off after this long without video (0 = never) */
    bool cec;            /* PINDI_OUT<n>_CEC=1: also put the TV in standby / wake it over HDMI-CEC */
    int brightness;      /* PINDI_OUT<n>_BRIGHTNESS: -50..50, 0 = unchanged (the display's gamma table) */

    /* Remote control over HDMI-CEC (experimental, PINDI_OUT<n>_CEC_REMOTE=1): the TV remote's buttons,
     * mapped to actions in the web UI (CEC_REMOTE_FILE). The CEC thread owns the device. */
    bool cec_remote;
    bool cec_forward;    /* buttons without a mapping go to the source (PINDI_OUT<n>_CEC_FORWARD) */
    struct forward fwd;  /* how the source is reached (forward.c) */
    int cec_tx;          /* CEC_TX_*: standby / wake for the CEC thread to send (atomic), 0 = none */
    pthread_t cec_thr;
    bool cec_thr_started;
    int shown_hold;      /* main thread: the hold the splash buffer was drawn for */
    /* o->lock: */
    int hold;            /* HOLD_*: the remote's Blank (black) or Splash, video held back */
    char cur_stream[160], cur_ip[64]; /* the stream (o->target) and source IP being looked for */
    char home_stream[160], home_ip[64], home_backup[160]; /* the saved source (or the web UI's last switch) */
    bool rc_pending;     /* a switch asked for by the remote, taken by the receiver thread (switch_poll) */
    char rc_stream[160], rc_ip[64], rc_backup[160];

    /* Overlay (PINDI_OUT<n>_OVERLAY): a second NDI stream with transparency (an alpha channel), on its own
     * plane above the video and blended there by the display hardware, per pixel. Not a chroma key: the
     * sender says how transparent each pixel is. Shown over video only (not the splash). */
    char ov_target[160], ov_ip[64];
    int crtc_idx;
    uint32_t ov_plane;   /* 0 = none (no overlay set, or no free plane) */
    struct { uint32_t fb, crtc, sx, sy, sw, sh, cx, cy, cw, ch, rot, blend, zpos; } op;
    uint64_t ov_coverage, ov_zpos; /* blend mode for straight (not premultiplied) alpha; zpos above the video */
    bool ov_premult;     /* no such blend mode: premultiply the pictures instead */
    bool ov_broken;      /* the display refused the overlay plane: no overlay (atomic) */
    bool ov_mute;        /* the mixer's overlay is off: it stays received but is not shown (atomic) */
    pthread_t ov_thr;
    bool ov_thr_started;
    char ov_st[448];     /* overlay receiver: its status as last written */
    /* o->lock: */
    struct buf ov[OV_NBUF];
    int ovstate[OV_NBUF];
    double ovaspect[OV_NBUF];
    int ov_pw, ov_ph;           /* size of the overlay pool (0: none yet) */
    int ov_ww, ov_wh;           /* size the overlay receiver needs */
    bool ov_want_realloc;
    bool ov_on;                 /* the overlay stream delivers pictures: show them over video */
    bool osd_on;                /* the pictures are the source list (osd.c): over the splash too */
    int ov_ready, ov_queued, ov_scanout;
    int ov_next;                /* main thread: what the commit in flight puts on the overlay plane (-1 off) */
    bool ov_touched;            /* main thread: the commit in flight changes the overlay plane */

    /* Audio playback (receiver thread only). */
    struct {
        snd_pcm_t *pcm;
        int rate;
        snd_pcm_uframes_t target, slack;
        uint64_t retry_at, last_frame;
        int16_t *buf;
        size_t cap;
        char info[160];
        uint64_t in, dropped, xruns, frames; /* samples received / not played, underruns, NDI frames */
        uint64_t max_gap, win_start;            /* longest wait between NDI audio frames (ms) */
        int64_t last_sent;                      /* the previous frame's NDI timestamp (100 ns UTC) */
        int extra_ms;                           /* added after underruns (jittery sender), kept per source */
        int logged_rate;
        snd_pcm_uframes_t win_min, pending_drop; /* lowest queue level in this 2 s window */
    } au;

    /* Latency of frames that reached the screen (main thread), published every 5 s. */
    struct { double pi_sum, pi_min, pi_max, tot_sum, tot_min, tot_max; int n, tot_n; uint64_t since; } lat;
    /* Frame pacing (o->lock): every frame goes on screen at its capture time + one delay, on the refresh
     * that time falls before, so a 30 fps source on 60 Hz shows each frame for exactly two refreshes
     * whatever the network and decoder jitter. The delay covers the slowest recent capture-to-ready time
     * and puts the due times mid-refresh, away from the boundary where jitter would flip frames between
     * neighbouring refreshes. It changes only when a frame was too slow (later), when a whole refresh is
     * to spare (one refresh earlier: same position) and when the source's and the display's clocks have
     * drifted the due times to a boundary (back to the middle: one planned 1- or 3-refresh frame). */
    struct {
        uint64_t vbl_us;  /* a recent vblank (monotonic us), from flips and vblank events */
        bool vbl_wait;    /* a vblank event is requested (main thread) */
        bool on;          /* timing known */
        bool center;      /* put the due times mid-refresh at the next chance */
        double lag_peak;  /* us: slowest recent capture -> ready time, decaying */
        double delay;     /* us from capture to on screen */
        double dev;       /* smoothed position of due times within a refresh, -0.5 .. 0.5 (0 = middle) */
        double last_pts;  /* monotonic us */
        uint64_t last_us;
        uint32_t held, late, moves; /* refreshes a frame waited for its time, frames shown late, delay moves */
        uint32_t full;                /* frames dropped because two were already waiting */
        double gap_min, gap_max;      /* us between consecutive capture times */
        double lag_min, lag_max;      /* us capture -> ready */
    } pace;
    uint64_t commit_us; /* when the last video frame was put up (commit_buf), monotonic us (atomic) */
    /* How many refreshes each video frame stayed on screen (cadence; [4] = 4 or more), main thread. */
    struct { uint64_t shown_us, log_since; uint32_t hist[5], log_hist[5]; } cad;

    /* Decode once (share_mu): outputs showing the same source use one receiver, the leader's, and put
     * its decoded buffers on their own planes - no copy; rotation, mirror, size and brightness stay
     * per output. vuse[b]: how many other outputs have this output's buffer b ready, queued or on
     * screen (it is not written to until 0). ext_*: a leader's buffer this output shows, and whose. */
    struct output *leader;  /* following this output's receiver, NULL = none */
    char share_src[256];    /* leader: the source its receiver is connected to, "" = not leading */
    char share_url[128], share_video[64];
    char share_ip[64];      /* leader: the source IP it accepts (RTP, SRT), "" = any */
    int share_bw;
    bool share_lost;        /* leader: no picture now (RTP, SRT: it waits on); followers show their splash */
    bool share_flush;       /* the owner reallocates its buffers: get its buffers off screen */
    int vuse[NBUF];
    int ext_ready, ext_ready2, ext_queued, ext_scanout;
    struct output *ext_ready_of, *ext_ready2_of, *ext_queued_of, *ext_scanout_of;

    /* Receiver thread. */
    pthread_t thr;
    bool thr_started;
    struct { char state[32], source[256], url[128], video[64], target[160]; } st;
};

extern struct output outs[MAX_OUT];
extern int nout;
extern pthread_mutex_t share_mu;
extern struct image splash_img;

#endif
