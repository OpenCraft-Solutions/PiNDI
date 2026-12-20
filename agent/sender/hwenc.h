/* The hardware H.264 encoder (V4L2): finding, opening, closing. */
#ifndef SENDER_HWENC_H
#define SENDER_HWENC_H

#include "common.h"

#include "ndi_frames.h"

struct mode;

/* ------------------------------------------------------------------ NDI|HX: hardware H.264 encoder */

/* With PINDI_IN<n>_CODEC=hx the stream is sent as NDI|HX: the Pi 3/4 hardware encoder
 * (bcm2835-codec, a V4L2 memory-to-memory device) makes H.264 from the UYVY pictures and the NDI
 * Advanced SDK sends it as is. No SpeedHQ encoding on the CPU, a tenth of the bandwidth. The
 * pipeline's NDI frames are then the encoder's input buffers: the workers convert into them
 * directly; O_SENDING = queued in the encoder. */
#define ENC_OUT_BUFS 4

struct hwenc {
    int fd;
    uint8_t *in_map[NOUT];
    size_t in_len[NOUT];
    uint8_t *out_map[ENC_OUT_BUFS];
    size_t out_len[ENC_OUT_BUFS];
    int bpl;            /* bytes per UYVY input line */
    uint8_t *pkt;       /* NDIlib_compressed_packet_t + frame + SPS/PPS */
    size_t pkt_cap;
    int64_t frame_100ns;
    uint64_t sent;
    int keys, forced; /* keyframes sent / forced for new receivers, since the last log */
    int conns;        /* receivers at the last frame: a new one gets a keyframe right away */
};

extern char enc_dev[32];
extern int (*ndi_target_bit_rate)(NDIlib_send_instance_t, const NDIlib_video_frame_v2_t *);
extern bool (*ndi_keyframe_required)(NDIlib_send_instance_t, const NDIlib_video_frame_v2_t *);

void hwenc_find(void);
void hwenc_close(struct hwenc *e);
void enc_ctrl(int fd, uint32_t id, int value);
bool hwenc_open(struct hwenc *e, const struct mode *m, NDIlib_send_instance_t send, const char *what, int n,
                       int kbps);

#endif
