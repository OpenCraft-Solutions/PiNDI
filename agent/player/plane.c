/* Placing buffers on planes: rotation, brightness, fitting, commits. */
#include "plane.h"
#include "buffer.h"
#include "device.h"
#include "output.h"
#include "overlay_plane.h"
#include "pacing.h"
#include "soft_scanout.h"

/* PINDI_OUT<n>_ROTATE (0/180) and _MIRROR (none/horizontal/vertical). The HVS can't do 90/270. */
uint64_t rotation_value(struct output *o)
{
    uint64_t v = !strcmp(o->rot_s, "180") ? DRM_MODE_ROTATE_180 : DRM_MODE_ROTATE_0;
    if (!strcasecmp(o->mirror_s, "horizontal"))
        v |= DRM_MODE_REFLECT_X;
    else if (!strcasecmp(o->mirror_s, "vertical"))
        v |= DRM_MODE_REFLECT_Y;
    return v;
}

/* Brightness through the display's gamma table: free (the HVS applies it to every pixel) and black
 * stays black. +50 lifts the mid-tones like a gamma of 2, -50 darkens them the same amount. Always
 * set, so going back to 0 undoes an earlier setting. */
void set_brightness(struct output *o)
{
    drmModeCrtc *c = drmModeGetCrtc(drm_fd, o->crtc_id);
    int size = c ? c->gamma_size : 0;
    drmModeFreeCrtc(c);
    if (size < 2) {
        if (o->brightness)
            LOG("display: output %d: no gamma table here, brightness ignored", o->n);
        return;
    }
    uint16_t *lut = malloc(sizeof *lut * size);
    if (!lut)
        return;
    double inv = pow(2.0, -o->brightness / 50.0);
    for (int i = 0; i < size; i++)
        lut[i] = (uint16_t)lround(pow((double)i / (size - 1), inv) * 65535.0);
    if (drmModeCrtcSetGamma(drm_fd, o->crtc_id, size, lut, lut, lut))
        LOG("display: output %d: brightness: %s", o->n, strerror(errno));
    else if (o->brightness)
        LOG("display: output %d: brightness %+d", o->n, o->brightness);
    free(lut);
}

void add_plane(drmModeAtomicReq *req, struct output *o, struct buf *b, int dx, int dy, int dw, int dh)
{
    uint32_t pl = o->plane_id;
    drmModeAtomicAddProperty(req, pl, o->pp.fb, b ? b->fb : 0);
    drmModeAtomicAddProperty(req, pl, o->pp.crtc, b ? o->crtc_id : 0);
    drmModeAtomicAddProperty(req, pl, o->pp.sx, 0);
    drmModeAtomicAddProperty(req, pl, o->pp.sy, 0);
    drmModeAtomicAddProperty(req, pl, o->pp.sw, b ? (uint64_t)b->w << 16 : 0);
    drmModeAtomicAddProperty(req, pl, o->pp.sh, b ? (uint64_t)b->h << 16 : 0);
    drmModeAtomicAddProperty(req, pl, o->pp.cx, dx);
    drmModeAtomicAddProperty(req, pl, o->pp.cy, dy);
    drmModeAtomicAddProperty(req, pl, o->pp.cw, dw);
    drmModeAtomicAddProperty(req, pl, o->pp.ch, dh);
    if (o->pp.rot && b)
        drmModeAtomicAddProperty(req, pl, o->pp.rot, o->rotation);
    /* YCbCr: HD video (NDI, H.264) uses the BT.709 colours, SD BT.601; the plane's default is 601. */
    if (o->pp.enc && b && (b->fmt == DRM_FORMAT_UYVY || b->fmt == DRM_FORMAT_NV16 || b->fmt == DRM_FORMAT_NV12))
        drmModeAtomicAddProperty(req, pl, o->pp.enc, b->h >= 720 ? o->enc_709 : o->enc_601);
}

/* The largest w x h rectangle of aspect ar (0 = the whole screen) centred on output o. */
void fit_rect(const struct output *o, double ar, int *x, int *y, int *w, int *h)
{
    int dw = o->W, dh = o->H;
    if (ar > 0) {
        dh = (int)(o->W / ar + 0.5);
        if (dh > o->H) {
            dh = o->H;
            dw = (int)(o->H * ar + 0.5);
        }
    }
    *x = (o->W - dw) / 2;
    *y = (o->H - dh) / 2;
    *w = dw;
    *h = dh;
}

/* Show buffer b on output o, letterboxed to aspect ar (0 = fill). Non-blocking, page-flip event. The overlay
 * goes with it: its newest picture over video, off over the splash. */
bool commit_buf(struct output *o, struct buf *b, double ar, int kind)
{
    int dx, dy, dw, dh;
    fit_rect(o, ar, &dx, &dy, &dw, &dh);
    bool soft = o->sw && b != &o->splash;
    bool ov = ov_pick(o, kind == P_VIDEO || kind == P_EXT), ov_failed = false;
    const struct buf *vid = b;
    if (soft) { /* drawn into a screen buffer here, which fills the screen; the overlay too, without a plane */
        double oar = 0;
        const struct buf *ovb = o->ov_soft ? ov_soft_pic(o, ov, &oar) : NULL;
        b = soft_frame(o, b, ar, ovb, oar);
        if (!b) {
            if (!o->commit_logged)
                LOG("display: output %d: no memory for %dx%d screen buffers", o->n, o->W, o->H);
            o->commit_logged = true;
            if (ov)
                ov_unpick(o);
            return false;
        }
        dx = dy = 0;
        dw = o->W;
        dh = o->H;
    }
    for (int attempt = 0; attempt < 3; attempt++) {
        drmModeAtomicReq *req = drmModeAtomicAlloc();
        add_plane(req, o, b, dx, dy, dw, dh);
        if (ov && !o->ov_soft)
            ov_add(req, o);
        int r = drmModeAtomicCommit(drm_fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, o);
        drmModeAtomicFree(req);
        if (!r) {
            o->pending = kind;
            if (kind == P_VIDEO)
                __atomic_store_n(&o->commit_us, clock_us(CLOCK_MONOTONIC), __ATOMIC_RELAXED);
            if (ov_failed) /* fine without it: the overlay was what the display refused */
                ov_refused(o);
            if (soft)
                soft_shown(o);
            o->soft_vid = soft ? vid : NULL;
            o->soft_ar = ar;
            return true;
        }
        if (errno == EINVAL && ov && !o->ov_soft) { /* never let the overlay take the video down with it */
            ov_unpick(o);
            ov = false;
            ov_failed = true;
            continue;
        }
        if (errno == EINVAL && o->rotation != DRM_MODE_ROTATE_0) {
            if (!o->rot_logged)
                LOG("display: output %d: rotate %s / mirror %s not supported here, ignoring",
                    o->n, o->rot_s, o->mirror_s);
            o->rot_logged = true;
            o->rotation = DRM_MODE_ROTATE_0;
            continue;
        }
        if (errno == EINVAL && !o->sw && (kind == P_VIDEO || kind == P_EXT) && !on_pi()) {
            /* A PC's display takes the format but not this picture (no scaling, say): software from now on. Not
             * on a Pi: its hardware decoder needs display buffers, and its display scales. */
            LOG("display: output %d: the display refused a %dx%d %.4s picture: converting in software",
                o->n, b->w, b->h, (const char *)&b->fmt);
            o->sw = true;
            if (ov)
                ov_unpick(o);
            return commit_buf(o, b, ar, kind);
        }
        if (errno != EBUSY && !o->commit_logged) {
            LOG("display: output %d: commit failed: %s", o->n, strerror(errno));
            o->commit_logged = true;
        }
        break;
    }
    if (ov)
        ov_unpick(o);
    return false;
}
