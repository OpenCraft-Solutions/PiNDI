/* A worker's frame published, in order: to this device's display (the local feed) and to NDI's sender. */
#include "worker_job.h"
#include "input.h"
#include "local_feed.h"

/* A black picture for half a second or more: logged when it ends (pipeline lock held). */
static void worker_black(struct worker_job *j)
{
    struct pipeline *pl = j->pl;
    struct worker *wk = j->wk;
    if (wk->dark && !pl->black_since) {
        pl->black_since = wk->time;
    } else if (!wk->dark && pl->black_since) {
        double secs = (wk->time - pl->black_since) / 1e7;
        if (secs >= 0.5)
            LOG("input %d: video: picture black for %.2f s", j->in->n, secs);
        pl->black_since = 0;
    }
}

void worker_publish(struct worker_job *j)
{
    struct pipeline *pl = j->pl;
    struct worker *wk = j->wk;
    pthread_mutex_lock(&pl->mu);
    while (pl->next != j->s && !pl->quit)
        pthread_cond_wait(&pl->cv, &pl->mu);
    if (j->ok && j->planar_ok)
        worker_black(j);
    if (j->ok) {
        if (j->local && j->planar_ok) {
            j->lf->slot_time[j->slot] = wk->time;
            j->lf->fmt = j->fmt;
            STORE(j->lf->slot_seq[j->slot], j->s);
            STORE(j->lf->seq, j->s);
        }
        if (j->to_ndi) { /* newest for the encoder; an older one still waiting is dropped */
            if (pl->pending >= 0)
                pl->ostate[pl->pending] = O_FREE;
            pl->pending = j->ob;
            pl->ostate[j->ob] = O_PENDING;
            pl->out_time[j->ob] = wk->time;
            pl->pframe = j->f;
            j->ob = -1;
        }
        pl->frames += !j->skip;
    } else {
        pl->damaged++;
    }
    if (j->ob >= 0)
        pl->ostate[j->ob] = O_FREE;
    pl->next = j->s + 1;
    wk->busy = false;
    pthread_cond_broadcast(&pl->cv);
    pthread_mutex_unlock(&pl->mu);
}
