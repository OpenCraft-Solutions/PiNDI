/* Frame pacing: showing pictures at their time on the vblank cadence. */
#include "pacing.h"
#include "output.h"

uint64_t clock_us(clockid_t id)
{
    struct timespec ts;
    clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* The display's refresh period, from the mode's timings (exact, unlike vrefresh). */
double refresh_us(const struct output *o)
{
    return o->mode.clock && o->mode.htotal && o->mode.vtotal
               ? (double)o->mode.htotal * o->mode.vtotal * 1000.0 / o->mode.clock
               : 1e6 / 60;
}

#define PACE_MARGIN_US 4000.0 /* on top of the slowest recent frame */

/* An NDI frame's capture time: PiNDI senders put it in the timecode (100 ns UTC); other senders'
 * timecodes are not times, so then the time the frame was sent. */
int64_t frame_pts(const NDIlib_video_frame_v2_t *v)
{
    int64_t d = v->timecode - v->timestamp;
    return v->timecode > 0 && d > -50000000 && d < 50000000 ? v->timecode : v->timestamp;
}

/* 100 ns UTC -> monotonic us (the realtime clock's offset now). */
static double pts_mono_us(int64_t pts)
{
    struct timespec rt, mt;
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_MONOTONIC, &mt);
    double off = (double)(rt.tv_sec - mt.tv_sec) * 1e6 + (double)(rt.tv_nsec - mt.tv_nsec) / 1e3;
    return (double)pts / 10.0 - off;
}

/* o->lock held: frame idx just became ready to show - update the pacing delay. */
void pace_note(struct output *o, int idx)
{
    if (!o->pacing || o->vsent[idx] == INT64_MAX)
        return;
    uint64_t now = clock_us(CLOCK_MONOTONIC);
    double pts = pts_mono_us(o->vsent[idx]), lag = (double)now - pts, per = refresh_us(o);
    if (!o->pace.on || fabs(pts - o->pace.last_pts) > 1e6 || lag < -1e6 || lag > 5e6) {
        o->pace.on = lag > -1e6 && lag < 5e6; /* a new stream, or the sender restarted */
        o->pace.lag_peak = lag;
        o->pace.delay = lag + PACE_MARGIN_US;
        o->pace.dev = 0;
        o->pace.center = true;
    } else {
        double gap = pts - o->pace.last_pts;
        if (!o->pace.gap_max || gap < o->pace.gap_min)
            o->pace.gap_min = gap;
        if (gap > o->pace.gap_max)
            o->pace.gap_max = gap;
        if (!o->pace.lag_max || lag < o->pace.lag_min)
            o->pace.lag_min = lag;
        if (lag > o->pace.lag_max)
            o->pace.lag_max = lag;
        /* Slowly forget a slow frame (2 ms/s), at once take a slower one. */
        o->pace.lag_peak -= (double)(now - o->pace.last_us) * 0.002;
        if (lag > o->pace.lag_peak)
            o->pace.lag_peak = lag;
    }
    o->pace.last_pts = pts;
    o->pace.last_us = now;
    double need = o->pace.lag_peak + PACE_MARGIN_US;
    if (need > o->pace.delay) { /* this frame was too slow for the delay */
        o->pace.delay = need;
        o->pace.center = true;
    } else if (need < o->pace.delay - per * 1.5) { /* a refresh to spare: one earlier, same position */
        o->pace.delay -= per;
        o->pace.moves++;
    }
    if (!o->pace.vbl_us)
        return;
    double x = (pts + o->pace.delay - (double)o->pace.vbl_us) / per;
    double d = x - floor(x) - 0.5; /* where this due time falls in its refresh: 0 = the middle */
    if (o->pace.center) {
        o->pace.dev = d;
    } else {
        double step = d - o->pace.dev;
        step -= floor(step + 0.5); /* the short way round (positions wrap at a refresh) */
        o->pace.dev += step * 0.05;
        o->pace.dev -= floor(o->pace.dev + 0.5);
    }
    if (o->pace.center || fabs(o->pace.dev) > 0.3) {
        o->pace.delay -= o->pace.dev * per;
        if (o->pace.delay < need)
            o->pace.delay += per;
        o->pace.dev = 0;
        o->pace.moves += !o->pace.center;
        o->pace.center = false;
    }
}

/* o->lock held: when frame idx should be on screen (monotonic us). */
double pace_due(struct output *o, int idx)
{
    return pts_mono_us(o->vsent[idx]) + o->pace.delay;
}

/* A vblank without a flip (requested while a frame waits for its time). */
void on_vblank(int fd, uint64_t seq, uint64_t ns, uint64_t data)
{
    (void)fd; (void)seq;
    struct output *o = (struct output *)(uintptr_t)data;
    pthread_mutex_lock(&o->lock);
    o->pace.vbl_us = ns / 1000;
    pthread_mutex_unlock(&o->lock);
    o->pace.vbl_wait = false;
}

/* A new video frame reached the screen at flip_us: count how long the one before it stayed up. */
void cadence_add(struct output *o, uint64_t flip_us)
{
    if (o->cad.shown_us) {
        long k = lrint((double)(flip_us - o->cad.shown_us) / refresh_us(o));
        k = k < 1 ? 1 : k > 4 ? 4 : k;
        o->cad.hist[k]++;
        o->cad.log_hist[k]++;
    }
    o->cad.shown_us = flip_us;
}
