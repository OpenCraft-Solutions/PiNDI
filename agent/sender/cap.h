/* Capturing from a device (capture.c): its state, and the steps run_device takes (cap_*.c). */
#ifndef SENDER_CAP_H
#define SENDER_CAP_H

#include "common.h"
#include "black.h"
#include "capture_mode.h"
#include "csi.h"
#include "csi_graph.h"
#include "pipeline.h"

#include <linux/videodev2.h>

struct input;

struct cap {
    struct input *in;
    NDIlib_send_instance_t send;
    int fd;
    struct capbuf buf[NCAP]; /* the device's buffers, mapped */
    int nbuf;
    int started; /* worker threads started */
    struct pipeline pl;
    bool ndi_started;
    struct mode m;
    char mode_desc[64];
    enum v4l2_buf_type type;
    bool streaming;
    uint64_t seq; /* next frame number to hand out */
    struct csi csi;
    const char *why; /* why an RTP or SRT input sends nothing */

    /* The capture loop. */
    int timeouts, cam, log_cam, log_sent, log_ndi, log_damaged, conns;
    int offered; /* PiNDI decoders taking the offer of H.264 over SRT */
    bool idle, local;
    int tally; /* as in the last status */
    uint64_t t0, t_log, conns_checked;
};

/* cap_open.c */
bool cap_mode(struct cap *s);
bool cap_buffers(struct cap *s);

/* cap_start.c */
void cap_encoder(struct cap *s);
bool cap_pipeline(struct cap *s);

/* cap_frame.c */
int cap_wait(struct cap *s);
void cap_frame(struct cap *s, struct v4l2_buffer *b);

/* cap_report.c */
void cap_status(struct cap *s, uint64_t now);
void cap_log(struct cap *s, uint64_t now);

#endif
