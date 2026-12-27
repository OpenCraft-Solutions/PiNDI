/* The overlay's plane: picking, adding and committing it. */
#include "overlay_plane.h"
#include "buffer.h"
#include "output.h"
#include "plane.h"
#include "soft_scanout.h"

/* Main thread: what the next commit puts on the overlay plane, and claim it (ov_next, ov_touched): the newest
 * overlay picture over video (show), else nothing. Returns false if the plane stays as it is. */
bool ov_pick(struct output *o, bool show)
{
    o->ov_touched = false;
    if (!o->ov_plane && !o->ov_soft)
        return false;
    pthread_mutex_lock(&o->lock);
    show = (show || o->osd_on) && o->ov_on && !o->ov_want_realloc && !o->ov_broken &&
           !__atomic_load_n(&o->ov_mute, __ATOMIC_RELAXED); /* the source list (osd.c): over the splash too */
    int idx = -1;
    if (show && o->ov_ready >= 0) {
        idx = o->ov_ready;
        o->ov_ready = -1;
        o->ovstate[idx] = B_QUEUED;
        o->ov_queued = idx;
    } else if (show) {
        idx = o->ov_scanout; /* nothing newer: the same picture stays */
    }
    pthread_mutex_unlock(&o->lock);
    if (idx == o->ov_scanout)
        return false;
    o->ov_next = idx;
    o->ov_touched = true;
    return true;
}

/* The overlay plane's part of a commit (ov_pick said what). */
void ov_add(drmModeAtomicReq *req, struct output *o)
{
    uint32_t pl = o->ov_plane;
    struct buf *b = o->ov_next >= 0 ? &o->ov[o->ov_next] : NULL;
    int x = 0, y = 0, w = 0, h = 0;
    if (b)
        fit_rect(o, o->ovaspect[o->ov_next], &x, &y, &w, &h);
    drmModeAtomicAddProperty(req, pl, o->op.fb, b ? b->fb : 0);
    drmModeAtomicAddProperty(req, pl, o->op.crtc, b ? o->crtc_id : 0);
    drmModeAtomicAddProperty(req, pl, o->op.sx, 0);
    drmModeAtomicAddProperty(req, pl, o->op.sy, 0);
    drmModeAtomicAddProperty(req, pl, o->op.sw, b ? (uint64_t)b->w << 16 : 0);
    drmModeAtomicAddProperty(req, pl, o->op.sh, b ? (uint64_t)b->h << 16 : 0);
    drmModeAtomicAddProperty(req, pl, o->op.cx, x);
    drmModeAtomicAddProperty(req, pl, o->op.cy, y);
    drmModeAtomicAddProperty(req, pl, o->op.cw, w);
    drmModeAtomicAddProperty(req, pl, o->op.ch, h);
    if (b && o->op.rot)
        drmModeAtomicAddProperty(req, pl, o->op.rot, o->rotation);
    if (b && o->op.blend && o->ov_coverage)
        drmModeAtomicAddProperty(req, pl, o->op.blend, o->ov_coverage);
    if (b && o->op.zpos)
        drmModeAtomicAddProperty(req, pl, o->op.zpos, o->ov_zpos);
}

/* Main thread: the commit that ov_pick claimed for failed: its picture waits for the next one. */
void ov_unpick(struct output *o)
{
    if (!o->ov_touched)
        return;
    o->ov_touched = false;
    pthread_mutex_lock(&o->lock);
    int q = o->ov_queued;
    o->ov_queued = -1;
    if (q >= 0 && o->ovstate[q] == B_QUEUED) {
        if (o->ov_ready < 0) {
            o->ovstate[q] = B_READY;
            o->ov_ready = q;
        } else {
            o->ovstate[q] = B_FREE;
        }
    }
    pthread_mutex_unlock(&o->lock);
}

/* o->lock held, page flip: the overlay plane now shows ov_next. */
void ov_flipped(struct output *o)
{
    if (!o->ov_touched)
        return;
    o->ov_touched = false;
    if (o->ov_scanout >= 0 && o->ov_scanout != o->ov_next && o->ovstate[o->ov_scanout] == B_SCANOUT)
        o->ovstate[o->ov_scanout] = B_FREE;
    o->ov_scanout = o->ov_next;
    if (o->ov_scanout >= 0)
        o->ovstate[o->ov_scanout] = B_SCANOUT;
    o->ov_queued = -1;
}

/* Main thread: the display refused the overlay plane's settings: no overlay on this output from now on. */
void ov_refused(struct output *o)
{
    if (__atomic_load_n(&o->ov_broken, __ATOMIC_RELAXED)) { /* even switching it off: stop trying */
        pthread_mutex_lock(&o->lock);
        o->ov_scanout = -1;
        pthread_mutex_unlock(&o->lock);
        return;
    }
    LOG("overlay: output %d: the display refused the overlay plane (%s): overlay off", o->n, strerror(EINVAL));
    __atomic_store_n(&o->ov_broken, true, __ATOMIC_RELAXED); /* the next commit takes it off the screen */
}

/* The overlay picture a software screen draws now (ov_pick said whether it changes), or NULL. */
const struct buf *ov_soft_pic(const struct output *o, bool picked, double *ar)
{
    int idx = picked ? o->ov_next : o->ov_scanout;
    if (idx < 0)
        return NULL;
    *ar = o->ovaspect[idx];
    return &o->ov[idx];
}

/* Main thread, a software screen: the overlay changed over unchanged video. The video picture is drawn again with
 * it; on the splash (no video) there is nothing to draw: it is only taken off. */
static bool ov_commit_soft(struct output *o, bool show)
{
    if (!ov_pick(o, show))
        return false;
    if (!o->soft_vid) {
        pthread_mutex_lock(&o->lock);
        ov_flipped(o);
        pthread_mutex_unlock(&o->lock);
        return false;
    }
    double oar = 0;
    const struct buf *ovb = ov_soft_pic(o, true, &oar);
    struct buf *b = soft_frame(o, o->soft_vid, o->soft_ar, ovb, oar);
    if (!b) {
        ov_unpick(o);
        return false;
    }
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    add_plane(req, o, b, 0, 0, o->W, o->H);
    int r = drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, o);
    drmModeAtomicFree(req);
    if (!r) {
        o->pending = P_OVERLAY;
        soft_shown(o);
        return true;
    }
    ov_unpick(o);
    return false;
}

/* Main thread: only the overlay plane changes (a new overlay picture over unchanged video, or it goes). */
bool ov_commit(struct output *o, bool show)
{
    if (o->ov_soft)
        return ov_commit_soft(o, show);
    if (!ov_pick(o, show))
        return false;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    ov_add(req, o);
    int r = drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, o);
    drmModeAtomicFree(req);
    if (!r) {
        o->pending = P_OVERLAY;
        return true;
    }
    int err = errno;
    ov_unpick(o);
    if (err == EINVAL)
        ov_refused(o);
    else if (err != EBUSY && !o->commit_logged) {
        LOG("overlay: output %d: commit failed: %s", o->n, strerror(err));
        o->commit_logged = true;
    }
    return false;
}
