/* Opening the display device and discovering its outputs and planes. */
#include "display.h"
#include "buffer.h"
#include "gpu_scanout.h"
#include "kms_prop.h"
#include "output.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* Whether a screen is plugged into any of the device's connectors. */
static bool any_connected(int fd, const drmModeRes *res)
{
    for (int i = 0; i < res->count_connectors; i++) {
        drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);
        bool on = c && c->connection == DRM_MODE_CONNECTED;
        if (c)
            drmModeFreeConnector(c);
        if (on)
            return true;
    }
    return false;
}

/* The firmware's framebuffer drivers: they stand in until the real driver loads, which then removes them. */
static bool firmware_fb(const char *name)
{
    return !strcmp(name, "simpledrm") || !strcmp(name, "efidrm") || !strcmp(name, "vesadrm");
}

/* Open the KMS device. Only vc4 for the first 10 s, then accept any KMS driver.
 * (Pi 4/5: card0 is the 3D GPU, the display controller is a separate card.)
 * With any driver (a PC), a device with a screen plugged in comes first, so a
 * graphics card wins over unused onboard graphics; a firmware framebuffer only
 * with firmware_ok (no real driver turned up in time). */
bool display_open(bool any_driver, bool firmware_ok)
{
    for (int pass = any_driver ? 0 : 1; pass < 2; pass++) {
        for (int i = 0; i < 8; i++) {
            char path[32];
            snprintf(path, sizeof path, "/dev/dri/card%d", i);
            int fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd < 0)
                continue;
            drmVersion *v = drmGetVersion(fd);
            bool want = v && (any_driver || strcmp(v->name, "vc4") == 0) && (firmware_ok || !firmware_fb(v->name));
            drmModeRes *res = want ? drmModeGetResources(fd) : NULL;
            if (res && res->count_connectors > 0 && res->count_crtcs > 0 &&
                (pass == 1 || any_connected(fd, res)) &&
                !drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) &&
                !drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1)) {
                LOG("display: using %s (%s)", path, v->name);
                drmModeFreeResources(res);
                drmFreeVersion(v);
                drm_fd = fd;
                return true;
            }
            if (res)
                drmModeFreeResources(res);
            if (v)
                drmFreeVersion(v);
            close(fd);
        }
    }
    return false;
}

static int conn_cmp(const void *a, const void *b)
{
    return strcmp(((const struct output *)a)->conn_name, ((const struct output *)b)->conn_name);
}

struct ov_used { uint32_t id[MAX_OUT]; int n; };

/* Whether plane property name can be set (immutable ones are reported, not set). */
static bool prop_mutable(uint32_t obj, const char *name)
{
    bool ok = false;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, obj, DRM_MODE_OBJECT_PLANE);
    for (uint32_t k = 0; props && k < props->count_props; k++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[k]);
        if (p && !strcmp(p->name, name))
            ok = !(p->flags & DRM_MODE_PROP_IMMUTABLE);
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return ok;
}

/* An overlay plane for o's CRTC that scans out ARGB8888, not taken by another output's overlay. */
static void ov_discover(struct output *o, drmModePlaneRes *pr, struct ov_used *used, const char *what)
{
    for (uint32_t p = 0; p < pr->count_planes && !o->ov_plane; p++) {
        drmModePlane *pl = drmModeGetPlane(drm_fd, pr->planes[p]);
        bool taken = false;
        for (int i = 0; pl && i < used->n; i++)
            taken |= used->id[i] == pl->plane_id;
        bool argb = false;
        for (uint32_t f = 0; pl && f < pl->count_formats; f++)
            argb |= pl->formats[f] == DRM_FORMAT_ARGB8888;
        if (pl && !taken && argb && (pl->possible_crtcs & (1u << o->crtc_idx)) &&
            prop_value(pl->plane_id, DRM_MODE_OBJECT_PLANE, "type") == DRM_PLANE_TYPE_OVERLAY)
            o->ov_plane = pl->plane_id;
        drmModeFreePlane(pl);
    }
    if (!o->ov_plane && o->sw) { /* drawn with the video instead (soft_scanout.c): straight alpha */
        o->ov_soft = true;
        o->ov_premult = false;
        LOG("%s: output %d: drawn by the player with the video", what, o->n);
        return;
    }
    if (!o->ov_plane) {
        LOG("%s: output %d: no free display plane for it", what, o->n);
        return;
    }
    used->id[used->n++] = o->ov_plane;
    uint32_t pl = o->ov_plane;
    o->op.fb = prop_id(pl, DRM_MODE_OBJECT_PLANE, "FB_ID");
    o->op.crtc = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
    o->op.sx = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_X");
    o->op.sy = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_Y");
    o->op.sw = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_W");
    o->op.sh = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_H");
    o->op.cx = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_X");
    o->op.cy = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
    o->op.cw = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_W");
    o->op.ch = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_H");
    o->op.rot = prop_id(pl, DRM_MODE_OBJECT_PLANE, "rotation");
    /* NDI's alpha is straight (not premultiplied): the "Coverage" blend mode, else premultiply ourselves. */
    o->op.blend = prop_mutable(pl, "pixel blend mode") ? prop_id(pl, DRM_MODE_OBJECT_PLANE, "pixel blend mode") : 0;
    o->ov_coverage = o->op.blend ? prop_enum(pl, DRM_MODE_OBJECT_PLANE, "pixel blend mode", "Coverage") : 0;
    o->ov_premult = !o->ov_coverage;
    /* Above the video plane: where the stacking order can be set, one more than the video's. */
    uint64_t primary_z = prop_value(o->plane_id, DRM_MODE_OBJECT_PLANE, "zpos");
    o->op.zpos = prop_mutable(pl, "zpos") ? prop_id(pl, DRM_MODE_OBJECT_PLANE, "zpos") : 0;
    o->ov_zpos = primary_z + 1;
    LOG("%s: output %d: plane %u (%s alpha%s)", what, o->n, pl, o->ov_premult ? "premultiplied" : "straight",
        o->op.zpos ? "" : ", fixed stacking order");
}

/* Find every display connector and give each its own CRTC and primary plane. */
void discover_outputs(void)
{
    drmModeRes *res = drmModeGetResources(drm_fd);
    drmModePlaneRes *pr = drmModeGetPlaneResources(drm_fd);
    uint32_t used_crtcs = 0;
    struct ov_used used_ov = { 0 };
    if (!res || !pr)
        goto out;

    /* The CRTC each connector is lit by now (the console's, at boot): it keeps it, and no other connector
     * takes it. A CRTC left on without its connector is refused by some drivers (amdgpu). */
    uint32_t lit[MAX_OUT * 4] = { 0 }, lit_crtcs = 0;
    for (int i = 0; i < res->count_connectors && i < MAX_OUT * 4; i++) {
        drmModeConnector *c = drmModeGetConnectorCurrent(drm_fd, res->connectors[i]);
        drmModeEncoder *enc = c && c->encoder_id ? drmModeGetEncoder(drm_fd, c->encoder_id) : NULL;
        for (int k = 0; enc && k < res->count_crtcs; k++)
            if (res->crtcs[k] == enc->crtc_id) {
                lit[i] = 1u << k;
                lit_crtcs |= 1u << k;
            }
        drmModeFreeEncoder(enc);
        drmModeFreeConnector(c);
    }

    for (int i = 0; i < res->count_connectors && nout < MAX_OUT; i++) {
        drmModeConnector *c = drmModeGetConnectorCurrent(drm_fd, res->connectors[i]);
        if (!c)
            continue;
        if (c->connector_type == DRM_MODE_CONNECTOR_WRITEBACK || c->connector_type == DRM_MODE_CONNECTOR_VIRTUAL) {
            drmModeFreeConnector(c);
            continue;
        }
        struct output *o = &outs[nout];
        memset(o, 0, sizeof *o);
        const char *tn = drmModeGetConnectorTypeName(c->connector_type);
        snprintf(o->conn_name, sizeof o->conn_name, "%s-%u", tn ? tn : "Unknown", c->connector_type_id);
        o->conn_id = c->connector_id;

        /* CRTC: the one already driving it if any, else the first free compatible one. */
        uint32_t possible = 0;
        for (int e = 0; e < c->count_encoders; e++) {
            drmModeEncoder *enc = drmModeGetEncoder(drm_fd, c->encoders[e]);
            if (enc)
                possible |= enc->possible_crtcs;
            drmModeFreeEncoder(enc);
        }
        int crtc_idx = -1;
        uint32_t own = i < MAX_OUT * 4 ? lit[i] & possible & ~used_crtcs : 0;
        for (int k = 0; k < res->count_crtcs && crtc_idx < 0; k++)
            if (own ? (own & (1u << k)) : (possible & (1u << k)) && !((used_crtcs | lit_crtcs) & (1u << k)))
                crtc_idx = k;
        for (int k = 0; k < res->count_crtcs && crtc_idx < 0; k++) /* all taken: any free one */
            if ((possible & (1u << k)) && !(used_crtcs & (1u << k)))
                crtc_idx = k;
        drmModeFreeConnector(c);
        if (crtc_idx < 0)
            continue;

        /* Primary plane for that CRTC, and what it can scan out. */
        for (uint32_t p = 0; p < pr->count_planes && !o->plane_id; p++) {
            drmModePlane *pl = drmModeGetPlane(drm_fd, pr->planes[p]);
            if (pl && (pl->possible_crtcs & (1u << crtc_idx)) &&
                prop_value(pl->plane_id, DRM_MODE_OBJECT_PLANE, "type") == DRM_PLANE_TYPE_PRIMARY) {
                o->plane_id = pl->plane_id;
                for (uint32_t f = 0; f < pl->count_formats; f++) {
                    o->has_uyvy |= pl->formats[f] == DRM_FORMAT_UYVY;
                    o->has_nv16 |= pl->formats[f] == DRM_FORMAT_NV16;
                    o->has_nv12 |= pl->formats[f] == DRM_FORMAT_NV12;
                }
            }
            drmModeFreePlane(pl);
        }
        if (!o->plane_id)
            continue;
        /* RGB only (a server's onboard graphics): video in software, as UYVY or NV12 in memory. */
        o->sw = !o->has_uyvy && !o->has_nv16 && !o->has_nv12;
        if (o->sw)
            o->has_uyvy = o->has_nv12 = true;

        used_crtcs |= 1u << crtc_idx;
        o->crtc_idx = crtc_idx;
        o->crtc_id = res->crtcs[crtc_idx];
        uint32_t pl = o->plane_id;
        o->pp.fb = prop_id(pl, DRM_MODE_OBJECT_PLANE, "FB_ID");
        o->pp.crtc = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
        o->pp.sx = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_X");
        o->pp.sy = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_Y");
        o->pp.sw = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_W");
        o->pp.sh = prop_id(pl, DRM_MODE_OBJECT_PLANE, "SRC_H");
        o->pp.cx = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_X");
        o->pp.cy = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
        o->pp.cw = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_W");
        o->pp.ch = prop_id(pl, DRM_MODE_OBJECT_PLANE, "CRTC_H");
        o->pp.rot = prop_id(pl, DRM_MODE_OBJECT_PLANE, "rotation");
        o->pp.enc = prop_id(pl, DRM_MODE_OBJECT_PLANE, "COLOR_ENCODING");
        o->enc_601 = prop_enum(pl, DRM_MODE_OBJECT_PLANE, "COLOR_ENCODING", "ITU-R BT.601 YCbCr");
        o->enc_709 = prop_enum(pl, DRM_MODE_OBJECT_PLANE, "COLOR_ENCODING", "ITU-R BT.709 YCbCr");
        o->p_mode = prop_id(o->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
        o->p_active = prop_id(o->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
        o->p_conn_crtc = prop_id(o->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
        nout++;
    }
    qsort(outs, nout, sizeof outs[0], conn_cmp);
    bool sw = false;
    for (int i = 0; i < nout; i++)
        sw |= outs[i].sw;
    if (sw)
        gpu_start();
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        o->n = i + 1;
        o->ext_ready = o->ext_ready2 = o->ext_queued = o->ext_scanout = -1;
        pthread_mutex_init(&o->lock, NULL);
        o->ready = o->ready2 = o->queued = o->scanout = o->last_video = -1;
        for (int b = 0; b < NBUF; b++)
            o->vstate[b] = B_NONE;
        o->ov_ready = o->ov_queued = o->ov_scanout = o->ov_next = -1;
        for (int b = 0; b < OV_NBUF; b++)
            o->ovstate[b] = B_NONE;
        LOG("display: output %d = %s (video as %s)", o->n, o->conn_name,
            o->sw ? "RGB, converted by the player" : o->has_uyvy ? "UYVY" : o->has_nv16 ? "NV16" : "RGB");
        /* Its own overlay, or the mixer's overlay on a program output (configure_mixer sets that up later). */
        bool mix_ovl = !strcmp(cfg("PINDI_MIXER", ""), "1") && *cfg("PINDI_MIXER_OVERLAY", "") &&
                       !strcmp(ocfg(o->n, "MIXER", ""), "program");
        if ((*ocfg(o->n, "OVERLAY", "") || mix_ovl) && strcmp(ocfg(o->n, "ENABLED", "1"), "0"))
            ov_discover(o, pr, &used_ov, "overlay");
    }
    /* The others: the plane shows the list of sources when the TV remote changes source (osd.c). After the
     * overlays, which come first; an output with a mixer role shows the mixer's pictures only. */
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (!o->ov_plane && !o->ov_soft && strcmp(ocfg(o->n, "ENABLED", "1"), "0") &&
            !(!strcmp(cfg("PINDI_MIXER", ""), "1") && *ocfg(o->n, "MIXER", "")))
            ov_discover(o, pr, &used_ov, "source list");
    }
out:
    drmModeFreePlaneResources(pr);
    drmModeFreeResources(res);
}
