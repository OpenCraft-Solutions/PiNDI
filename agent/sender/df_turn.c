/* Deflicker: a worker's turn, in picture order. */
#include "df_turn.h"
#include "capture_mode.h"
#include "deflicker.h"
#include "input.h"
#include "local_feed.h"
#include "pipeline.h"

/* Deflicker, in frame order: count this frame's block brightness (mean, NULL for a frame that isn't
 * decoded) into the averages and work out its gains (wk->df_gain). Every frame takes its turn once. */
void df_turn(struct worker *wk, const uint16_t *mean)
{
    struct pipeline *pl = wk->pl;
    struct deflicker *d = pl->df;
    wk->df_on = false;
    if (!d)
        return;
    pthread_mutex_lock(&pl->mu);
    while (pl->df_next != wk->seq && !pl->quit)
        pthread_cond_wait(&pl->cv, &pl->mu);
    if (mean) {
        /* After a gap (nobody received, no signal) the old averages say nothing about this picture. */
        if (d->last_time && (wk->time < d->last_time || wk->time - d->last_time > 5000000)) {
            memset(d->cnt, 0, sizeof d->cnt);
            memset(d->over, 0, sizeof d->over);
        }
        d->last_time = wk->time;
        float peak = 0;
        bool any = false;
        for (int b = 0; b < DF_NB; b++) {
            uint32_t m = mean[b];
            if (d->cnt[b]) {
                float avg = (float)d->sum[b] / d->cnt[b], dev = (float)m - avg;
                if (fabsf(dev) > d->limit * fmaxf(avg, 8 * 16)) {
                    int sg = dev > 0 ? 1 : -1;
                    d->over[b] = (int8_t)(d->over[b] * sg > 0 ? d->over[b] + sg : sg);
                    if (abs(d->over[b]) >= d->persist) { /* a real change: start again from here */
                        d->cnt[b] = 0;
                        d->over[b] = 0;
                    }
                } else {
                    d->over[b] = 0;
                }
            }
            if (!d->cnt[b])
                d->sum[b] = 0;
            if (d->cnt[b] == d->win)
                d->sum[b] -= d->hist[d->pos][b]; /* the oldest frame of this block's window */
            else
                d->cnt[b]++;
            d->hist[d->pos][b] = (uint16_t)m;
            d->sum[b] += m;
            float avg = (float)d->sum[b] / d->cnt[b], g = 1;
            if (avg >= 4 * 16 && m >= 16) /* not in the dark, where noise is all there is */
                g = avg / m;
            g = g < d->gmin ? d->gmin : g > d->gmax ? d->gmax : g;
            uint16_t gq = (uint16_t)lrintf(g * 256);
            wk->df_gain[b] = gq;
            if (gq != 256) {
                any = true;
                float c = fabsf(g - 1);
                peak = c > peak ? c : peak;
            }
        }
        d->pos = (d->pos + 1) % d->win;
        d->peak = peak > d->peak ? peak : d->peak;
        d->frames++;
        wk->df_on = any;
    }
    pl->df_next = wk->seq + 1;
    pthread_cond_broadcast(&pl->cv);
    pthread_mutex_unlock(&pl->mu);
}
