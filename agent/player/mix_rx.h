/* The mixer's receivers and its helpers for the program/preview thread. */
#ifndef PLAYER_MIX_RX_H
#define PLAYER_MIX_RX_H

#include "common.h"

struct output;

/* ---- program and preview */

/* One of the two full-quality receivers: for source k (0 = none). */
struct mix_rx {
    NDIlib_recv_instance_t recv;
    int k;
    char src[256], url[128], vid[48];
    bool got;                    /* a frame since it connected */
    uint64_t start, alive, frame; /* ms: connected, last seen connected, last frame */
    int tally;                   /* what the sender was told: 0 nothing, MIX_PROGRAM, MIX_PREVIEW; -1 not yet */
    NDIlib_video_frame_v2_t last; /* its newest frame, kept: a cut shows it at once (senders of still pictures */
    bool held;                    /* send one only now and then) */
};

NDIlib_recv_color_format_e mix_color(int k);
bool mix_fields(const NDIlib_video_frame_v2_t *v, int k);
bool mix_ovl_wanted(const struct output *o);
bool mix_is_behind(void);
int mix_preview_fps(void);
int mix_thumb_fps(void);
int mix_ovl_ms(void);
long mem_available_mb(void);
void mix_ovl_put(const NDIlib_video_frame_v2_t *v);
void mix_rx_close(struct mix_rx *r);
void mix_post(struct output **os, int n, const NDIlib_video_frame_v2_t *v, uint8_t *buf, bool uniform,
                     uint64_t recv_us);
const uint8_t *mix_uyvy(const NDIlib_video_frame_v2_t *v, uint8_t *buf);
void mix_blend(const uint8_t *a, const uint8_t *b, uint8_t *d, size_t n, int t);
void mix_status(struct output **os, int n, const struct mix_rx *r, uint64_t now);

#endif
