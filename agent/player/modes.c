/* Display modes: choosing one, and publishing the list. */
#include "modes.h"
#include "device.h"
#include "output.h"

/* The monitor's modes for the web UI, one "WxH@R" per line (preferred first, marked "*"), no duplicates. */
void modes_publish(struct output *o, drmModeConnector *c)
{
    char buf[4096] = "\n", m[32], ms[32], path[64]; /* leading newline: entries are "\n...\n" for lookups */
    size_t len = 1;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < c->count_modes; i++) {
            drmModeModeInfo *mi = &c->modes[i];
            if ((mi->flags & DRM_MODE_FLAG_INTERLACE) || (!(mi->type & DRM_MODE_TYPE_PREFERRED)) != pass)
                continue;
            snprintf(m, sizeof m, "\n%dx%d@%d\n", mi->hdisplay, mi->vdisplay, mi->vrefresh);
            snprintf(ms, sizeof ms, "\n%dx%d@%d*\n", mi->hdisplay, mi->vdisplay, mi->vrefresh);
            if (!strstr(buf, m) && !strstr(buf, ms) && len + strlen(ms) < sizeof buf)
                len += snprintf(buf + len, sizeof buf - len, "%s", (pass ? m : ms) + 1);
        }
    snprintf(path, sizeof path, RUN_DIR "/out%d.modes", o->n);
    write_file_atomic(path, buf + 1);
}

bool pick_mode(struct output *o, drmModeConnector *c, drmModeModeInfo *out)
{
    int w = 0, h = 0, r = 0;
    const char *want = o->mode_failed ? "" : ocfg(o->n, "MODE", "");
    if (*want && sscanf(want, "%dx%d@%d", &w, &h, &r) >= 2) {
        for (int i = 0; i < c->count_modes; i++) {
            drmModeModeInfo *m = &c->modes[i];
            if (m->hdisplay == w && m->vdisplay == h && !(m->flags & DRM_MODE_FLAG_INTERLACE) &&
                (!r || (int)m->vrefresh == r)) {
                *out = *m;
                return true;
            }
        }
        LOG("display: output %d: mode %s not offered by the monitor", o->n, want);
    }
    /* The monitor's preferred mode, unless it is bigger than 1080p (4K TVs often prefer
     * 4K30, which would halve the frame rate): then the best mode up to 1080p. */
    for (int i = 0; i < c->count_modes; i++)
        if ((c->modes[i].type & DRM_MODE_TYPE_PREFERRED) && c->modes[i].hdisplay <= 1920 &&
            c->modes[i].vdisplay <= 1080) {
            *out = c->modes[i];
            return true;
        }
    int best = -1;
    for (int i = 0; i < c->count_modes; i++) {
        drmModeModeInfo *m = &c->modes[i];
        if ((m->flags & DRM_MODE_FLAG_INTERLACE) || m->hdisplay > 1920 || m->vdisplay > 1080)
            continue;
        if (best < 0 || m->hdisplay * m->vdisplay > c->modes[best].hdisplay * c->modes[best].vdisplay ||
            (m->hdisplay * m->vdisplay == c->modes[best].hdisplay * c->modes[best].vdisplay &&
             m->vrefresh > c->modes[best].vrefresh))
            best = i;
    }
    if (best < 0 && c->count_modes > 0)
        best = 0;
    if (best < 0)
        return false;
    *out = c->modes[best];
    return true;
}
