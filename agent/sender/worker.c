/* Decode workers: a captured frame to a picture (worker_mjpeg.c or worker_raw.c), published in order
 * (worker_publish.c). */
#include "worker.h"
#include "df_turn.h"
#include "input.h"
#include "local_feed.h"
#include "thumb.h"
#include "worker_job.h"

#include <linux/videodev2.h>

/* An NDI buffer for this frame: only if one is free (else the encoder is busy: no NDI for it). */
static int worker_ndi_buffer(struct pipeline *pl)
{
    int ob = -1;
    pthread_mutex_lock(&pl->mu);
    for (int i = 0; i < NOUT && ob < 0; i++)
        if (pl->ostate[i] == O_FREE) {
            ob = i;
            pl->ostate[i] = O_FILLING;
        }
    pthread_mutex_unlock(&pl->mu);
    return ob;
}

static void worker_frame(struct worker *wk)
{
    struct pipeline *pl = wk->pl;
    struct worker_job j = { .wk = wk, .pl = pl, .in = pl->in, .m = &pl->m, .lf = pl->in->lf, .s = wk->seq,
                            .ob = -1, .ok = true, .planar_ok = true, .fmt = LOCAL_422P };
    const struct mode *m = j.m;
    if (wk->len && thumb_due(j.in))
        thumb_frame(j.in, m, wk->src, wk->len);
    j.slot = (int)(j.s % LOCAL_SLOTS);
    j.ysz = (size_t)m->w * m->h;
    j.local = wk->local && j.lf && j.in->lf_frames;
    j.base = j.local ? j.in->lf_frames + (size_t)j.slot * j.lf->slot_size : wk->planes;
    wk->dark = false;
    if (j.local)
        STORE(j.lf->slot_seq[j.slot], 0);
    if (wk->ndi)
        j.ob = worker_ndi_buffer(pl);
    j.to_ndi = j.ob >= 0;
    j.out = j.to_ndi ? pl->out[j.ob] : NULL;
    j.f = (NDIlib_video_frame_v2_t){
        .xres = m->w, .yres = m->h,
        .frame_rate_N = (int)m->den, .frame_rate_D = (int)m->num,
        .picture_aspect_ratio = 0,
        .frame_format_type = NDIlib_frame_format_type_progressive,
        /* When the picture was captured: receivers pace frames by it (PINDI_OUT<n>_PACING). */
        .timecode = wk->time ? wk->time : NDIlib_send_timecode_synthesize,
        .p_data = j.out,
    };
    j.skip = !j.to_ndi && !j.local;
    if (j.skip) {
        /* Nobody takes this frame: the encoder is still busy (the Pi 3/4 H.264 encoder manages about
         * 1080p30, so half of a 60 fps card's frames) and there is no local display. Don't decode it. */
    } else if (m->fourcc == V4L2_PIX_FMT_MJPEG) {
        worker_mjpeg(&j);
    } else {
        worker_raw(&j);
    }
    if (!j.df_done)
        df_turn(wk, NULL); /* not decoded: its turn all the same, or the next frame would wait for it */
    worker_publish(&j); /* in order */
}

void *worker_thread(void *arg)
{
    struct worker *wk = arg;
    struct pipeline *pl = wk->pl;
    for (;;) {
        pthread_mutex_lock(&pl->mu);
        while (!pl->quit && !wk->busy)
            pthread_cond_wait(&pl->cv, &pl->mu);
        bool quit = pl->quit;
        pthread_mutex_unlock(&pl->mu);
        if (quit)
            break;
        worker_frame(wk);
    }
    return NULL;
}

/* Wait until every frame handed out so far is published (NDI may then be flushed or sent to directly). */
void pipeline_drain(struct pipeline *pl, uint64_t next_seq)
{
    pthread_mutex_lock(&pl->mu);
    while (pl->next < next_seq)
        pthread_cond_wait(&pl->cv, &pl->mu);
    pthread_mutex_unlock(&pl->mu);
}
