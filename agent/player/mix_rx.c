/* The mixer's receivers and its helpers for the program/preview thread. */
#include "mix_rx.h"
#include "frame.h"
#include "mix_compose.h"
#include "mix_state.h"
#include "output.h"
#include "overlay_blend.h"
#include "overlay_rx.h"
#include "status.h"

/* The colour format of the mixer's receivers of source k (1-based), where UYVY is shown: as the sender's codec
 * gives it (UYVY, or UYVA with alpha: a plane after the picture, ignored), not converted. A source with alpha in
 * UYVY_BGRA would come as BGRA, made RGB by the NDI library, then YUV again here: twice the work, each frame. That
 * format gives fields of interlaced sources apart, though: those, once seen (mix_fields), as whole frames. */
NDIlib_recv_color_format_e mix_color(int k)
{
    return k >= 1 && k <= MIX_SRC && __atomic_load_n(&mix.fields[k - 1], __ATOMIC_RELAXED)
               ? NDIlib_recv_color_format_UYVY_BGRA
               : NDIlib_recv_color_format_fastest;
}

/* Frame v from source k is a field: noted, the receiver to be made again (frames). */
bool mix_fields(const NDIlib_video_frame_v2_t *v, int k)
{
    if (v->frame_format_type != NDIlib_frame_format_type_field_0 &&
        v->frame_format_type != NDIlib_frame_format_type_field_1)
        return false;
    if (k >= 1 && k <= MIX_SRC && !__atomic_exchange_n(&mix.fields[k - 1], true, __ATOMIC_RELAXED))
        LOG("mixer: source %d (%s): interlaced, received again as whole frames", k, mix_label(k));
    return true;
}

/* Overlay thread of output o: NDI PROGRAM wants its pictures. */
bool mix_ovl_wanted(const struct output *o)
{
    return o == mix_ovl_out && __atomic_load_n(&mix.ovl_want, __ATOMIC_RELAXED);
}


/* While the device is behind (mix.behind), the operator's pictures come fewer a second; the program never does. */
bool mix_is_behind(void)
{
    return __atomic_load_n(&mix.behind, __ATOMIC_RELAXED);
}

int mix_preview_fps(void)
{
    int f = mix.preview_fps;
    return mix_is_behind() && (!f || f > 15) ? 15 : f;
}

int mix_thumb_fps(void)
{
    return mix_is_behind() && mix.thumb_fps > 5 ? 5 : mix.thumb_fps;
}

/* The overlay for NDI PROGRAM: converted at most every this many ms. */
int mix_ovl_ms(void)
{
    return mix_is_behind() ? 66 : 33;
}

/* MemAvailable in MB, or -1. */
long mem_available_mb(void)
{
    long kb = -1;
    char line[128];
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "MemAvailable: %ld", &kb) == 1)
            break;
    if (f)
        fclose(f);
    return kb < 0 ? -1 : kb / 1024;
}

/* Overlay thread: picture v (NULL: none) for NDI PROGRAM. */
void mix_ovl_put(const NDIlib_video_frame_v2_t *v)
{
    pthread_mutex_lock(&mix.ovl_lock);
    mix.ovl_has = v && mix.ovl_y && mix.ovl_a && mv_ovl_take(v, mix.ovl_y, mix.ovl_a, 1920, 1080);
    __atomic_add_fetch(&mix.ovl_seq, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&mix.ovl_lock);
}

void mix_rx_close(struct mix_rx *r)
{
    if (r->held)
        ndi->recv_free_video_v2(r->recv, &r->last);
    r->held = false;
    if (r->recv)
        ndi->recv_destroy(r->recv);
    r->recv = NULL;
    r->got = false;
    r->vid[0] = 0;
    r->tally = -1;
}

/* Program and preview frames all go to their outputs as 1920x1080 UYVY (see mix_post). */

/* A frame to outputs os (n of them). Where the plane takes UYVY, every frame is made 1920x1080 UYVY first if it
 * isn't (scaled in its aspect ratio, RGB converted): a new size or pixel format makes an output put its splash up
 * while it changes its buffers, and a cut between two sources must not do that. buf: 1920x1080x2 bytes. */
void mix_post(struct output **os, int n, const NDIlib_video_frame_v2_t *v, uint8_t *buf, bool uniform,
                     uint64_t recv_us)
{
    if (!n)
        return;
    NDIlib_video_frame_v2_t u;
    if (uniform && buf && mix_uniform(v, buf, &u))
        v = &u;
    for (int i = 0; i < n; i++)
        post_frame(os[i], v, recv_us);
}

/* For the crossfade: frame v's picture as 1920x1080 UYVY (3840 bytes a row): its own data if it is one, else
 * made one in buf. NULL: it can't be shown. */
const uint8_t *mix_uyvy(const NDIlib_video_frame_v2_t *v, uint8_t *buf)
{
    uint32_t cc = (uint32_t)v->FourCC;
    if ((cc == NDIlib_FourCC_video_type_UYVY || cc == NDIlib_FourCC_video_type_UYVA) && v->xres == 1920 &&
        v->yres == 1080 && v->line_stride_in_bytes == 3840)
        return v->p_data;
    NDIlib_video_frame_v2_t u;
    return mix_uniform(v, buf, &u) ? buf : NULL;
}

/* d = a faded into b, t of 256 of the way (bytes of UYVY: the same mix for luma and chroma). */
void mix_blend(const uint8_t *a, const uint8_t *b, uint8_t *d, size_t n, int t)
{
    for (size_t i = 0; i < n; i++)
        d[i] = (uint8_t)((a[i] * (256 - t) + b[i] * t) >> 8);
}

/* Status of the program or preview outputs (list os, n of them) for receiver r. */
void mix_status(struct output **os, int n, const struct mix_rx *r, uint64_t now)
{
    for (int i = 0; i < n; i++) {
        struct output *o = os[i];
        if (r->k && strcmp(o->target, mix.src[r->k - 1].stream)) { /* what its splash says it waits for */
            snprintf(o->target, sizeof o->target, "%s", mix.src[r->k - 1].stream);
            snprintf(o->source_ip, sizeof o->source_ip, "%s", mix.src[r->k - 1].ip);
        }
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        pthread_mutex_unlock(&o->lock);
        if (!usable)
            status_set(o, "no monitor", "", "", "");
        else if (!r->k)
            status_set(o, "no sources set up", "", "", "");
        else if (!r->recv)
            status_set(o, "searching", "", "", "");
        else if (!r->got || now - r->frame > 3000)
            status_set(o, r->got ? "connected, no frames" : "connecting", r->src, r->url, "");
        else
            status_set(o, "playing", r->src, r->url, r->vid);
    }
}
