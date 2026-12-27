/* The main thread's work for an output: flips, buffers, commits. */
#include "output_service.h"
#include "buffer.h"
#include "latency.h"
#include "output.h"
#include "output_power.h"
#include "overlay_plane.h"
#include "pacing.h"
#include "plane.h"
#include "share.h"
#include "soft_scanout.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

void on_flip(int fd, unsigned seq, unsigned sec, unsigned usec, unsigned crtc, void *data)
{
    (void)fd; (void)seq; (void)crtc;
    struct output *o = data;
    uint64_t flip_us = (uint64_t)sec * 1000000 + usec;
    pthread_mutex_lock(&o->lock);
    o->pace.vbl_us = flip_us;
    ov_flipped(o);
    if (o->pending == P_OVERLAY) { /* only the overlay changed: the video plane shows what it showed */
        pthread_mutex_unlock(&o->lock);
        o->pending = P_NONE;
        return;
    }
    /* Whatever is on screen now replaces a leader's buffer shown before. */
    pthread_mutex_lock(&share_mu);
    ext_release(o->ext_scanout_of, o->ext_scanout);
    o->ext_scanout = -1;
    o->ext_scanout_of = NULL;
    if (o->pending == P_EXT) {
        o->ext_scanout = o->ext_queued;
        o->ext_scanout_of = o->ext_queued_of;
        o->ext_queued = -1;
        o->ext_queued_of = NULL;
    } else {
        ext_release(o->ext_queued_of, o->ext_queued); /* a commit that didn't show it */
        o->ext_queued = -1;
        o->ext_queued_of = NULL;
    }
    struct output *L = o->ext_scanout_of;
    int li = o->ext_scanout;
    pthread_mutex_unlock(&share_mu);
    if (o->pending == P_VIDEO || o->pending == P_EXT) {
        if (o->scanout >= 0)
            o->vstate[o->scanout] = B_FREE;
        o->scanout = o->pending == P_VIDEO ? o->queued : -1;
        if (o->scanout >= 0) {
            o->last_video = o->scanout;
            o->vstate[o->scanout] = B_SCANOUT;
            latency_add(o, o->vsent[o->scanout], o->vrecv[o->scanout], flip_us);
            cadence_add(o, flip_us);
        } else if (L) { /* the leader's buffer is held for us (vuse): its times stay put */
            latency_add(o, L->vsent[li], L->vrecv[li], flip_us);
            cadence_add(o, flip_us);
        }
        o->queued = -1;
        o->on_splash = false;
        o->splash_since = 0;
    } else if (o->pending == P_SPLASH) {
        if (!o->on_splash)
            o->splash_since = now_ms();
        if (o->scanout >= 0)
            o->vstate[o->scanout] = B_FREE;
        o->scanout = -1;
        o->on_splash = true;
        o->cad.shown_us = 0;
    }
    pthread_mutex_unlock(&o->lock);
    o->pending = P_NONE;
}

static void ov_realloc(struct output *o);

/* Main thread: push the next thing to the screen if the output is idle. */
void output_service(struct output *o)
{
    if (!o->active || o->pending != P_NONE)
        return;
    pthread_mutex_lock(&o->lock);

    if (o->want_realloc) {
        bool writing = o->thumb_reading;
        for (int b = 0; b < NBUF; b++)
            writing |= o->vstate[b] == B_WRITING;
        pthread_mutex_lock(&share_mu);
        for (int b = 0; b < NBUF; b++)
            if (o->vuse[b]) { /* shown by other outputs: they put their splash up first */
                writing = true;
                o->share_flush = true;
            }
        pthread_mutex_unlock(&share_mu);
        if (!o->on_splash) {
            pthread_mutex_unlock(&o->lock);
            commit_buf(o, &o->splash, 0, P_SPLASH); /* get the old buffers off screen first */
            return;
        }
        if (writing) {
            pthread_mutex_unlock(&o->lock);
            return;
        }
        pool_free(o);
        o->pw = o->ww;
        o->ph = o->wh;
        o->pfmt = o->wfmt;
        o->want_realloc = false;
        /* Drawn in software, a picture is copied to the screen when it is shown, so fewer are kept. */
        int ok = 0, nb = o->sw ? NBUF_SW : NBUF;
        for (int b = 0; b < nb; b++)
            if ((o->sw ? soft_buf_create : buf_create)(o->pw, o->ph, o->pfmt, &o->vid[b])) {
                o->vstate[b] = B_FREE;
                ok++;
            }
        o->cant_display = ok < 2; /* one buffer would freeze on the first frame: treat as failure */
        if (o->cant_display) {
            LOG("video: output %d: cannot display %dx%d (not enough video memory) - try receive quality "
                "\"low-bandwidth preview\"", o->n, o->pw, o->ph);
            int w = o->pw, h = o->ph;
            uint32_t f = o->pfmt;
            pool_free(o);
            o->pw = w; /* remembered, so frames of this size are refused instead of retried */
            o->ph = h;
            o->pfmt = f;
        } else {
            LOG("video: output %d: %dx%d %.4s", o->n, o->pw, o->ph, (const char *)&o->pfmt);
        }
        pthread_mutex_unlock(&o->lock);
        return;
    }

    if (o->identify || o->hold) { /* Identify, or the remote's Blank / Splash: the splash buffer, no video */
        ready_clear(o);
        bool show = !o->on_splash;
        pthread_mutex_unlock(&o->lock);
        if (show)
            commit_buf(o, &o->splash, 0, P_SPLASH);
        return;
    }

    /* After identifying: put the last picture back if the source sends nothing new (screen
     * captures only send on change). Its buffer is untouched while it is still free. */
    if (o->restore_video) {
        o->restore_video = false;
        int idx = o->last_video;
        if (o->ready < 0 && idx >= 0 && o->vstate[idx] == B_FREE && !o->want_splash) {
            o->vstate[idx] = B_READY;
            o->ready = idx;
        }
    }

    /* A frame of the receiver this output follows (or a flush: its buffers are needed back). */
    pthread_mutex_lock(&share_mu);
    struct output *L = o->ext_ready_of;
    int li = o->ext_ready;
    bool flush = (o->ext_scanout_of && o->ext_scanout_of->share_flush) ||
                 (o->ext_ready_of && o->ext_ready_of->share_flush);
    if (flush) {
        ext_clear_ready(o);
        L = NULL;
    } else if (L && o->ready < 0 && !o->identify && !o->hold) {
        if (o->ext_ready2 < 0) {
            o->backlog = 0;
        } else if (++o->backlog >= BACKLOG_DROP) { /* a standing backlog: skip a frame to lose it */
            ext_release(L, li);
            L = o->ext_ready2_of;
            li = o->ext_ready2;
            o->ext_ready2 = -1;
            o->ext_ready2_of = NULL;
            o->backlog = 0;
        }
        o->ext_queued = li;
        o->ext_queued_of = L;
        o->ext_ready = o->ext_ready2;
        o->ext_ready_of = o->ext_ready2_of;
        o->ext_ready2 = -1;
        o->ext_ready2_of = NULL;
    } else {
        L = NULL;
    }
    pthread_mutex_unlock(&share_mu);
    if (flush && !o->on_splash) {
        pthread_mutex_unlock(&o->lock);
        commit_buf(o, &o->splash, 0, P_SPLASH);
        return;
    }
    if (L) {
        o->want_splash = false;
        pthread_mutex_unlock(&o->lock);
        pthread_mutex_lock(&L->lock); /* aspect: written before the frame was published */
        double ar = L->vaspect[li];
        pthread_mutex_unlock(&L->lock);
        if (!commit_buf(o, &L->vid[li], ar, P_EXT)) {
            pthread_mutex_lock(&share_mu);
            ext_release(o->ext_queued_of, o->ext_queued);
            o->ext_queued = -1;
            o->ext_queued_of = NULL;
            pthread_mutex_unlock(&share_mu);
        }
        return;
    }

    if (o->ready >= 0 && o->pacing && o->pace.on && o->pace.vbl_us && o->vsent[o->ready] != INT64_MAX) {
        double per = refresh_us(o), now = (double)clock_us(CLOCK_MONOTONIC);
        double next = (double)o->pace.vbl_us + per * (floor((now - (double)o->pace.vbl_us) / per) + 1);
        if (o->ready2 >= 0 && pace_due(o, o->ready2) <= next) { /* both due: the older one is late */
            o->vstate[o->ready] = B_FREE;
            o->ready = o->ready2;
            o->ready2 = -1;
            o->pace.late++;
        }
        if (pace_due(o, o->ready) > next) { /* not yet: look again at the next refresh */
            o->pace.held++;
            pthread_mutex_unlock(&o->lock);
            if (!o->pace.vbl_wait) {
                if (drmCrtcQueueSequence(drm_fd, o->crtc_id,
                                         DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS, 1, NULL,
                                         (uint64_t)(uintptr_t)o) == 0) {
                    o->pace.vbl_wait = true;
                } else {
                    LOG("video: output %d: no vblank events (%s): frame pacing off", o->n, strerror(errno));
                    o->pacing = false;
                }
            }
            return;
        }
    }
    if (o->ready >= 0) {
        if (o->ready2 < 0 || (o->pacing && o->pace.on)) {
            o->backlog = 0;
        } else if (++o->backlog >= BACKLOG_DROP) { /* a standing backlog: skip a frame to lose it */
            o->vstate[o->ready] = B_FREE;
            o->ready = o->ready2;
            o->ready2 = -1;
            o->backlog = 0;
        }
        int idx = o->ready;
        double ar = o->vaspect[idx];
        o->ready = o->ready2;
        o->ready2 = -1;
        o->vstate[idx] = B_QUEUED;
        o->queued = idx;
        pthread_mutex_unlock(&o->lock);
        if (!commit_buf(o, &o->vid[idx], ar, P_VIDEO)) {
            pthread_mutex_lock(&o->lock);
            if (o->vstate[idx] == B_QUEUED)
                o->vstate[idx] = B_FREE;
            o->queued = -1;
            pthread_mutex_unlock(&o->lock);
        }
        return;
    }

    if (o->want_splash && !o->on_splash) {
        pthread_mutex_unlock(&o->lock);
        commit_buf(o, &o->splash, 0, P_SPLASH);
        return;
    }

    /* The overlay on its own: a new picture over unchanged video (senders of graphics send on change only),
     * or off (its stream went, its size changed). A new pool once its pictures are off the screen. */
    if (o->ov_plane || o->ov_soft) {
        if (o->ov_want_realloc && o->ov_scanout < 0 && o->ov_queued < 0)
            ov_realloc(o);
        bool want = (!o->on_splash || o->osd_on) && o->ov_on && !o->ov_want_realloc && !o->ov_broken &&
                    !__atomic_load_n(&o->ov_mute, __ATOMIC_RELAXED);
        if ((want && o->ov_ready >= 0) || (!want && o->ov_scanout >= 0)) {
            pthread_mutex_unlock(&o->lock);
            ov_commit(o, !o->on_splash || o->osd_on);
            return;
        }
    }
    pthread_mutex_unlock(&o->lock);
}

/* o->lock held, overlay off the screen: buffers for the overlay receiver's picture size. */
static void ov_realloc(struct output *o)
{
    for (int b = 0; b < OV_NBUF; b++)
        if (o->ovstate[b] == B_WRITING)
            return; /* the receiver finishes its picture first */
    for (int b = 0; b < OV_NBUF; b++) {
        buf_destroy(&o->ov[b]);
        o->ovstate[b] = B_NONE;
    }
    o->ov_ready = o->ov_queued = o->ov_scanout = -1;
    o->ov_pw = o->ov_ph = 0;
    o->ov_want_realloc = false;
    if (!o->ov_ww || !o->ov_wh)
        return;
    int ok = 0;
    for (int b = 0; b < OV_NBUF; b++)
        if ((o->ov_soft ? soft_buf_create : buf_create)(o->ov_ww, o->ov_wh, DRM_FORMAT_ARGB8888, &o->ov[b])) {
            o->ovstate[b] = B_FREE;
            ok++;
        }
    if (ok < 2) {
        LOG("overlay: output %d: cannot display %dx%d (not enough video memory)", o->n, o->ov_ww, o->ov_wh);
        for (int b = 0; b < OV_NBUF; b++) {
            buf_destroy(&o->ov[b]);
            o->ovstate[b] = B_NONE;
        }
        __atomic_store_n(&o->ov_broken, true, __ATOMIC_RELAXED);
        return;
    }
    o->ov_pw = o->ov_ww;
    o->ov_ph = o->ov_wh;
    LOG("overlay: output %d: %dx%d with alpha", o->n, o->ov_pw, o->ov_ph);
}
