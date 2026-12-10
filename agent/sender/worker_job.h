/* One captured frame being decoded by a worker (worker.c): what it goes to, and the steps (worker_mjpeg.c,
 * worker_raw.c, worker_publish.c). */
#ifndef SENDER_WORKER_JOB_H
#define SENDER_WORKER_JOB_H

#include "common.h"
#include "capture_mode.h"
#include "pipeline.h"

struct input;
struct local_feed;

struct worker_job {
    struct worker *wk;
    struct pipeline *pl;
    struct input *in;
    const struct mode *m;
    struct local_feed *lf;
    uint64_t s; /* the frame's number */
    int slot;   /* its slot in the local feed */
    size_t ysz;
    bool local;    /* for this device's own display (the local feed) */
    uint8_t *base; /* the planar picture: in the local feed, else the worker's own planes */
    int ob;        /* NDI buffer for this frame (-1: none free, the encoder is busy: no NDI) */
    bool to_ndi;
    uint8_t *out; /* pl->out[ob] */
    NDIlib_video_frame_v2_t f;
    bool ok, planar_ok, df_done;
    uint32_t fmt; /* LOCAL_422P or LOCAL_420P */
    bool skip;    /* nobody takes it: not decoded */
};

/* worker_mjpeg.c */
void worker_mjpeg(struct worker_job *j);

/* worker_raw.c */
void worker_raw(struct worker_job *j);

/* worker_publish.c */
void worker_publish(struct worker_job *j);

#endif
