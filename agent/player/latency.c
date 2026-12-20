/* The latency figure: glass-to-glass estimates, published. */
#include "latency.h"
#include "device.h"
#include "output.h"
#include "pacing.h"

/* A video frame reached the screen at flip_us (monotonic, from the vblank event). */
void latency_add(struct output *o, int64_t sent, uint64_t recv_us, uint64_t flip_us)
{
    if (!o->lat.n && !o->lat.tot_n) {
        o->lat.pi_min = o->lat.tot_min = 1e9;
        o->lat.pi_max = o->lat.tot_max = -1e9;
    }
    double pi = (double)(int64_t)(flip_us - recv_us) / 1000.0;
    o->lat.pi_sum += pi;
    o->lat.pi_min = fmin(o->lat.pi_min, pi);
    o->lat.pi_max = fmax(o->lat.pi_max, pi);
    o->lat.n++;
    if (sent != INT64_MAX) {
        /* Sender time is UTC: move the flip time from the monotonic to the realtime clock. */
        int64_t offset_us = (int64_t)clock_us(CLOCK_REALTIME) - (int64_t)clock_us(CLOCK_MONOTONIC);
        double tot = ((double)((int64_t)flip_us + offset_us) * 10.0 - (double)sent) / 10000.0;
        o->lat.tot_sum += tot;
        o->lat.tot_min = fmin(o->lat.tot_min, tot);
        o->lat.tot_max = fmax(o->lat.tot_max, tot);
        o->lat.tot_n++;
    }
}

/* Every 5 s: write the averages for the web UI (empty file when no video is shown). */
void latency_publish(struct output *o, uint64_t now)
{
    if (now - o->lat.since < 5000)
        return;
    char path[64], buf[384] = "";
    snprintf(path, sizeof path, RUN_DIR "/out%d.latency", o->n);
    if (o->lat.n)
        snprintf(buf, sizeof buf, "pi_avg=%.1f\npi_min=%.1f\npi_max=%.1f\n", o->lat.pi_sum / o->lat.n,
                 o->lat.pi_min, o->lat.pi_max);
    if (o->lat.tot_n)
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "total_avg=%.1f\ntotal_min=%.1f\ntotal_max=%.1f\n",
                 o->lat.tot_sum / o->lat.tot_n, o->lat.tot_min, o->lat.tot_max);
    if (o->lat.n)
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "frames=%d\n", o->lat.n);
    if (o->lat.n && o->lat.since) /* new video frames that reached the screen per second */
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "fps=%.2f\n",
                 o->lat.n * 1000.0 / (double)(now - o->lat.since));
    uint32_t *h = o->cad.hist;
    if (h[1] + h[2] + h[3] + h[4]) /* frames on screen for 1, 2, 3, 4+ refreshes */
        snprintf(buf + strlen(buf), sizeof buf - strlen(buf), "cadence=%u %u %u %u\nrefresh=%.3f\n", h[1], h[2],
                 h[3], h[4], 1e6 / refresh_us(o));
    write_file_atomic(path, buf);
    memset(&o->lat, 0, sizeof o->lat);
    memset(o->cad.hist, 0, sizeof o->cad.hist);
    o->lat.since = now;
    h = o->cad.log_hist;
    if (!o->cad.log_since)
        o->cad.log_since = now;
    if (now - o->cad.log_since >= 60000) {
        if (h[1] + h[2] + h[3] + h[4])
            LOG("video: output %d: frames on screen for 1/2/3/4+ refreshes: %u/%u/%u/%u (%.3f Hz)%s", o->n, h[1],
                h[2], h[3], h[4], 1e6 / refresh_us(o), o->pacing ? "" : ", pacing off");
        if (o->pacing && o->pace.on) {
            pthread_mutex_lock(&o->lock);
            LOG("video: output %d: pacing: on screen %.0f ms after capture, %u refreshes waited, %u frames late, "
                "%u delay moves", o->n, o->pace.delay / 1000, o->pace.held, o->pace.late, o->pace.moves);
            LOG("video: output %d: pacing: capture times %.1f-%.1f ms apart, ready %.0f-%.0f ms after capture, "
                "%u dropped (queue full)", o->n, o->pace.gap_min / 1000, o->pace.gap_max / 1000,
                o->pace.lag_min / 1000, o->pace.lag_max / 1000, o->pace.full);
            o->pace.held = o->pace.late = o->pace.moves = o->pace.full = 0;
            o->pace.gap_min = o->pace.gap_max = o->pace.lag_min = o->pace.lag_max = 0;
            pthread_mutex_unlock(&o->lock);
        }
        memset(o->cad.log_hist, 0, sizeof o->cad.log_hist);
        o->cad.log_since = now;
    }
}
