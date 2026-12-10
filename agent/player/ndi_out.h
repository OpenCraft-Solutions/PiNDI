/* The mixer's NDI outputs (PROGRAM, PREVIEW, MULTIVIEW). */
#ifndef PLAYER_NDI_OUT_H
#define PLAYER_NDI_OUT_H

#include "common.h"

/* An NDI output of the mixer (PROGRAM, PREVIEW, MULTIVIEW): 1920x1080 UYVY pictures from one mixer thread
 * (ndi_out_buf, then ndi_out_commit). Its own thread sends the newest (NDI compresses on the sending thread, so
 * a slow compression never holds up the mixer; pictures in between are dropped) and sends the last one again every
 * 200 ms while nothing newer comes, so a receiver that connects during a still (BLANK, a lost source) gets a
 * picture. While no one receives it, the mixer hands it a picture only every 200 ms. */
struct ndi_out {
    char name[16];
    bool on;                 /* set up (PINDI_MIXER_NDI_<NAME>) */
    int max_fps;             /* at most this many pictures a second (0: as they come) */
    NDIlib_send_instance_t send;
    pthread_t thr;
    bool started;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t *buf[3];         /* by index: spare (the mixer fills it), pending, sending */
    int spare, pending, sending;
    bool fresh;              /* pending holds a picture not sent yet */
    int fr_n, fr_d;          /* the pending picture's frame rate */
    int conns;               /* receivers connected (atomic) */
    uint64_t last_put;       /* the mixer thread's: when it last handed one over */
    uint64_t sent;           /* pictures sent (atomic) */
    uint8_t *mvb;            /* where its picture is made for the multiview while none is handed over (big_on) */
    uint64_t mv_at;          /* the mixer thread's: when the multiview last got one */
};

#define NDI_OUT_SZ ((size_t)1920 * 1080 * 2)
/* The multiview's large views: NDI PREVIEW's and PROGRAM's pictures, half their size. */
#define MIX_BIG_W 960
#define MIX_BIG_H 540

bool ndi_out_wants(struct ndi_out *o, uint64_t now);
uint8_t *ndi_out_buf(struct ndi_out *o);
void ndi_out_commit(struct ndi_out *o, int n, int d, uint64_t now);
void ndi_out_put(struct ndi_out *o, const uint8_t *uyvy, int n, int d, uint64_t now);
void ndi_out_audio(struct ndi_out *o, const NDIlib_audio_frame_v3_t *a);
void ndi_out_start(struct ndi_out *o);
void ndi_out_stop(struct ndi_out *o);

#endif
