/* The NDI send thread. */
#include "ndi_send.h"
#include "alt_send.h"
#include "capture_mode.h"
#include "deflicker.h"
#include "hx_step.h"
#include "input.h"
#include "local_feed.h"
#include "ndi_frames.h"
#include "pipeline.h"

void *ndi_thread(void *arg)
{
    struct pipeline *pl = arg;
    /* Below the decoders: this device's own display comes first. The SDK's encoder threads are
     * started by the first send and inherit this. */
    setpriority(PRIO_PROCESS, (id_t)gettid(), 10);
    int prev = -1; /* NDI keeps using an async frame until the next send (or a NULL flush) returns */
    pthread_mutex_lock(&pl->mu);
    for (;;) {
        if (pl->hx) {
            bool queued = false;
            for (int k = 0; k < NOUT; k++)
                queued |= pl->ostate[k] == O_SENDING;
            while (!pl->quit && pl->pending < 0 && !queued)
                pthread_cond_wait(&pl->cv, &pl->mu);
            if (pl->quit)
                break;
            int i = pl->pending;
            pl->pending = -1;
            if (i >= 0)
                pl->ostate[i] = O_SENDING;
            pthread_mutex_unlock(&pl->mu);
            hx_step(pl, i, i >= 0 ? 0 : 3);
            pthread_mutex_lock(&pl->mu);
            pthread_cond_broadcast(&pl->cv);
            continue;
        }
        while (!pl->quit && pl->pending < 0 && !(pl->flush && prev >= 0)) {
            if (!pl->alt_on) {
                pthread_cond_wait(&pl->cv, &pl->mu);
                continue;
            }
            /* The offer's encoder is open: wake now and then to close it once nobody takes it. */
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            if (pthread_cond_timedwait(&pl->cv, &pl->mu, &ts) == ETIMEDOUT) {
                pthread_mutex_unlock(&pl->mu);
                alt_step(pl, -1, NULL);
                pthread_mutex_lock(&pl->mu);
            }
        }
        if (pl->quit)
            break;
        int i = pl->pending;
        NDIlib_video_frame_v2_t f = pl->pframe;
        bool to_ndi = pl->ndi_conns > 0 || !pl->in->offer;
        pl->pending = -1;
        if (i >= 0)
            pl->ostate[i] = O_SENDING;
        pthread_mutex_unlock(&pl->mu);
        if (pl->in->offer)
            alt_step(pl, i, i >= 0 ? &f : NULL);
        if (i >= 0 && !to_ndi) { /* only PiNDI decoders over SRT take it: NDI needn't encode it too */
            if (prev >= 0)
                ndi->send_send_video_async_v2(pl->send, NULL); /* NDI lets go of the last one */
            pthread_mutex_lock(&pl->mu);
            if (prev >= 0)
                pl->ostate[prev] = O_FREE;
            prev = -1;
            pl->ostate[i] = O_FREE;
            pthread_cond_broadcast(&pl->cv);
            continue;
        }
        uint64_t t = now_ms();
        ndi->send_send_video_async_v2(pl->send, i >= 0 ? &f : NULL); /* waits for the previous frame */
        if (now_ms() - t > 200)
            LOG("NDI took %llu ms to take a video frame", (unsigned long long)(now_ms() - t));
        if (pl->alt_on)
            alt_drain(pl); /* what the encoder finished meanwhile */
        pthread_mutex_lock(&pl->mu);
        if (prev >= 0)
            pl->ostate[prev] = O_FREE;
        prev = i;
        if (i >= 0)
            pl->ndi_sent++;
        pthread_cond_broadcast(&pl->cv);
    }
    pthread_mutex_unlock(&pl->mu);
    return NULL;
}

/* Wait until NDI has let go of every frame (before sending to it directly, or stopping). */
void ndi_wait_idle(struct pipeline *pl)
{
    pthread_mutex_lock(&pl->mu);
    pl->flush = true;
    pthread_cond_broadcast(&pl->cv);
    for (;;) {
        bool busy = pl->pending >= 0;
        for (int i = 0; i < NOUT; i++)
            busy |= pl->ostate[i] == O_SENDING;
        if (!busy)
            break;
        pthread_cond_wait(&pl->cv, &pl->mu);
    }
    pl->flush = false;
    pthread_mutex_unlock(&pl->mu);
}
