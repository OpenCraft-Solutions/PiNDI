/* The hardware H.264 decoder (V4L2): finding, opening, closing. */
#ifndef PLAYER_HWDEC_H
#define PLAYER_HWDEC_H

#include "common.h"

struct output;

/* ------------------------------------------------------------------ hardware H.264 decoding */

/* The NDI library decodes NDI|HX in software on one core: a Pi 3 manages a few frames per second
 * at 1080p. The Pi 3/4 have a hardware H.264 decoder (bcm2835-codec, a V4L2 memory-to-memory
 * device). For H.264 streams the receiver asks NDI for the compressed frames and feeds them to it;
 * the decoder writes the pictures straight into the output's NV12 buffers (DMABUF), which are then
 * shown like any other frame. Buffer states: B_WRITING = queued in the decoder. */

#define HW_IN_BUFS 4

/* NDIlib_compressed_packet_t (Processing.NDI.Advanced.h): it precedes each compressed frame. */
struct ndi_packet {
    int32_t version; /* structure size: the frame data starts this many bytes in */
    uint32_t fourcc;
    int64_t pts, dts;
    uint64_t reserved;
    uint32_t flags; /* 1 = keyframe */
    uint32_t data_size, extra_data_size; /* extra data (SPS/PPS) follows the frame data */
};

struct hwdec {
    int fd;
    struct { uint8_t *map; size_t len; bool queued; } in[HW_IN_BUFS];
    bool cap_on;          /* capture queue set up with the output's buffers */
    bool want_cap;        /* the decoder knows the stream format: set the capture queue up */
    int cw, ch, vw, vh;   /* coded and visible size */
    int dmabuf[NBUF];
    bool need_key;        /* skip to the next keyframe (start, or after a dropped frame) */
    uint32_t seq;
    struct { int64_t sent; uint64_t recv; } meta[16];
    double aspect;
    uint64_t decoded, fed;
};

extern char hw_dev[32];

void hwdec_scan(char *dev, size_t n);
void hwdec_find(void);
int xioctl(int fd, unsigned long req, void *arg);
void hwdec_cap_stop(struct output *o, struct hwdec *d);
void hwdec_close(struct output *o, struct hwdec *d);
bool hwdec_open(struct output *o, struct hwdec *d, const char *dev, int w, int h);

#endif
