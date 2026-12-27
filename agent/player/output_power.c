/* Turning outputs on and off. */
#include "output_power.h"
#include "buffer.h"
#include "device.h"
#include "image.h"
#include "modes.h"
#include "output.h"
#include "plane.h"
#include "share.h"
#include "soft_scanout.h"
#include "splash.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* Free the video buffers. Caller holds o->lock and has made sure none is on screen. */
void pool_free(struct output *o)
{
    share_forget(o);
    for (int b = 0; b < NBUF; b++) {
        buf_destroy(&o->vid[b]);
        o->vstate[b] = B_NONE;
    }
    o->pw = o->ph = 0;
    o->pfmt = 0;
    o->ready = o->ready2 = o->queued = o->scanout = o->last_video = -1;
}

/* The overlay plane off, in a commit that switches the output off. */
static void ov_off(drmModeAtomicReq *req, struct output *o)
{
    if (!o->ov_plane)
        return;
    drmModeAtomicAddProperty(req, o->ov_plane, o->op.fb, 0);
    drmModeAtomicAddProperty(req, o->ov_plane, o->op.crtc, 0);
}

void output_disable(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    o->usable = false;
    pthread_mutex_unlock(&o->lock);
    /* Let a receiver (or the preview) finish with a frame before its buffer goes away. */
    for (int tries = 0; tries < 100; tries++) {
        bool writing = o->thumb_reading;
        pthread_mutex_lock(&o->lock);
        for (int b = 0; b < NBUF; b++)
            writing |= o->vstate[b] == B_WRITING;
        for (int b = 0; b < OV_NBUF; b++)
            writing |= o->ovstate[b] == B_WRITING;
        pthread_mutex_unlock(&o->lock);
        if (!writing)
            break;
        usleep(10000);
    }
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    add_plane(req, o, NULL, 0, 0, 0, 0);
    ov_off(req, o);
    drmModeAtomicAddProperty(req, o->conn_id, o->p_conn_crtc, 0);
    drmModeAtomicAddProperty(req, o->crtc_id, o->p_active, 0);
    drmModeAtomicAddProperty(req, o->crtc_id, o->p_mode, 0);
    if (drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL))
        LOG("display: output %d: disable failed: %s", o->n, strerror(errno));
    drmModeAtomicFree(req);
    pthread_mutex_lock(&o->lock);
    pool_free(o);
    o->want_realloc = false;
    for (int b = 0; b < OV_NBUF; b++) {
        buf_destroy(&o->ov[b]);
        o->ovstate[b] = B_NONE;
    }
    o->ov_ready = o->ov_queued = o->ov_scanout = o->ov_next = -1;
    o->ov_pw = o->ov_ph = 0;
    o->ov_touched = false;
    pthread_mutex_unlock(&o->lock);
    buf_destroy(&o->splash);
    soft_free(o);
    o->soft_vid = NULL;
    free(o->base);
    free(o->comp);
    o->base = o->comp = NULL;
    if (o->mode_blob)
        drmModeDestroyPropertyBlob(drm_fd, o->mode_blob);
    o->mode_blob = 0;
    o->active = false;
    o->pending = P_NONE;
    o->shown_ip[0] = 0;
}

/* Turn a disabled output's signal off (the kernel console may have lit it up at boot). */
void output_off(struct output *o)
{
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    add_plane(req, o, NULL, 0, 0, 0, 0);
    ov_off(req, o);
    drmModeAtomicAddProperty(req, o->conn_id, o->p_conn_crtc, 0);
    drmModeAtomicAddProperty(req, o->crtc_id, o->p_active, 0);
    drmModeAtomicAddProperty(req, o->crtc_id, o->p_mode, 0);
    if (drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL))
        LOG("display: output %d: cannot switch off: %s", o->n, strerror(errno));
    else
        LOG("display: output %d (%s): disabled", o->n, o->conn_name);
    drmModeAtomicFree(req);
}

/* Mode-set a connected output and put the splash on it (blocking). */
bool output_enable(struct output *o)
{
    drmModeConnector *c = drmModeGetConnector(drm_fd, o->conn_id); /* probes EDID */
    bool ok = false;
    if (!c || c->connection != DRM_MODE_CONNECTED)
        goto out;
    modes_publish(o, c);
    if (!pick_mode(o, c, &o->mode))
        goto out;
    o->W = o->mode.hdisplay;
    o->H = o->mode.vdisplay;
    if (drmModeCreatePropertyBlob(drm_fd, &o->mode, sizeof o->mode, &o->mode_blob))
        goto out;
    if (!buf_create(o->W, o->H, DRM_FORMAT_XRGB8888, &o->splash))
        goto out;
    o->base = malloc((size_t)o->W * o->H * 4);
    o->comp = malloc((size_t)o->W * o->H * 4);
    render_fit(o->base, o->W, o->H, &splash_img);
    o->active = true;
    char ip[64];
    read_ip(ip, sizeof ip);
    splash_update_text(o, ip, true);
    o->rotation = rotation_value(o);

    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        drmModeAtomicReq *req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, o->conn_id, o->p_conn_crtc, o->crtc_id);
        drmModeAtomicAddProperty(req, o->crtc_id, o->p_mode, o->mode_blob);
        drmModeAtomicAddProperty(req, o->crtc_id, o->p_active, 1);
        add_plane(req, o, &o->splash, 0, 0, o->W, o->H);
        ov_off(req, o);
        ok = !drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
        drmModeAtomicFree(req);
        if (!ok && o->rotation != DRM_MODE_ROTATE_0) {
            LOG("display: output %d: rotate %s / mirror %s not supported here, ignoring",
                o->n, o->rot_s, o->mirror_s);
            o->rotation = DRM_MODE_ROTATE_0;
        } else if (!ok) {
            break;
        }
    }
    if (!ok) {
        LOG("display: output %d: mode set %dx%d@%d failed: %s", o->n, o->W, o->H, o->mode.vrefresh, strerror(errno));
        if (!o->mode_failed && *ocfg(o->n, "MODE", "")) {
            LOG("display: output %d: falling back to the automatic mode", o->n);
            o->mode_failed = true; /* the next hotplug poll (1 s) retries without it */
        }
        o->active = false;
        buf_destroy(&o->splash);
        free(o->base);
        free(o->comp);
        o->base = o->comp = NULL;
        drmModeDestroyPropertyBlob(drm_fd, o->mode_blob);
        o->mode_blob = 0;
        goto out;
    }
    if (o->rotation != DRM_MODE_ROTATE_0)
        LOG("display: output %d: rotate %s, mirror %s", o->n, o->rot_s, o->mirror_s);
    LOG("display: output %d (%s): %dx%d@%d", o->n, o->conn_name, o->W, o->H, o->mode.vrefresh);
    set_brightness(o);
    pthread_mutex_lock(&o->lock);
    o->on_splash = true;
    o->want_splash = false;
    o->usable = true;
    pthread_mutex_unlock(&o->lock);
    o->splash_since = now_ms();
    o->pending = P_NONE;
    o->commit_logged = false;
out:
    drmModeFreeConnector(c);
    return ok;
}
