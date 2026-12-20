/* The program/preview thread's state from start to end: its outputs, buffers and receivers. */
#include "mav.h"
#include "audio_out.h"
#include "mix_sources.h"
#include "mix_state.h"
#include "ndi_out.h"
#include "uyvy.h"

static void mav_roles(struct mav *s)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->disabled)
            continue;
        if (o->mix_role == MIX_PROGRAM)
            s->P[s->np++] = s->A[s->na++] = o;
        else if (o->mix_role == MIX_PREVIEW)
            s->V[s->nv++] = s->A[s->na++] = o;
    }
}

/* Blank: a black frame on the program outputs, in their format (UYVY, else 32-bit). */
static void mav_black(struct mav *s)
{
    s->black = (NDIlib_video_frame_v2_t){ .xres = 1920, .yres = 1080, .frame_rate_N = 30, .frame_rate_D = 1,
                                          .picture_aspect_ratio = 16.0f / 9.0f, .timestamp = INT64_MAX,
                                          .frame_format_type = NDIlib_frame_format_type_progressive };
    s->black.FourCC = s->uniform ? NDIlib_FourCC_video_type_UYVY : NDIlib_FourCC_video_type_BGRX;
    s->black.line_stride_in_bytes = s->uniform ? 3840 : 7680;
    s->black.p_data = malloc((size_t)s->black.line_stride_in_bytes * 1080);
    if (s->black.p_data) {
        if (s->uniform)
            uyvy_fill(s->black.p_data, 3840, 0, 0, 1920, 1080, 16, 128, 128);
        else
            memset(s->black.p_data, 0, (size_t)7680 * 1080);
    }
}

/* False: nothing for this thread to do. */
bool mav_init(struct mav *s)
{
    *s = (struct mav){ .fade_from = -1, .rx = { { .tally = -1 }, { .tally = -1 } }, .shown_slot = -1,
                      .orx = { .tally = -1 } };
    mav_roles(s);
    s->NP = &mix.ndi[0];
    s->NV = &mix.ndi[1];
    s->nout_on = s->NP->started || s->NV->started;
    s->mv_on = mix.big_on;
    if (!s->na && !s->nout_on && !s->mv_on)
        return false;
    /* The plane decides the pixel format, as in receiver(); BGRA (a source with alpha) can go on any plane. Only
     * NDI outputs: UYVY, what they send. */
    s->uniform = !s->na || s->A[0]->has_uyvy || s->A[0]->has_nv16;
    s->ubuf = s->uniform ? malloc(MAV_FSZ) : NULL;
    s->fa = s->uniform ? malloc(MAV_FSZ) : NULL;
    s->fb = s->uniform ? malloc(MAV_FSZ) : NULL;
    s->fo = s->uniform ? malloc(MAV_FSZ) : NULL;
    s->can_fade = s->fa && s->fb && s->fo;
    mav_black(s);
    bool fz = s->NP->started || s->mv_on || mix.composed;
    s->fz = fz ? malloc(MAV_FSZ) : NULL;
    s->fzc = fz ? malloc(MAV_FSZ) : NULL;
    s->publish_sources = mix_sources_owner(MIX_PROGRAM) || mix_sources_owner(MIX_PREVIEW);
    s->stats_ms = atoi(cfg("PINDI_STATS_SEC", "60")) * 1000;
    for (int i = 0; i < s->np; i++)
        if (strcasecmp(s->P[i]->audio_s, "off"))
            audio_info(s->P[i], "");
    for (int i = 0; i < s->nv; i++)
        audio_info(s->V[i], "off (preview)");
    s->want_orx = (s->nout_on || s->mv_on || mix.composed) && *mix.ovl;
    s->oy = s->want_orx ? malloc(NDI_OUT_SZ) : NULL;
    s->oa = s->want_orx ? malloc((size_t)1920 * 1080) : NULL;
    if (!s->oy || !s->oa)
        s->want_orx = false;
    return true;
}

void mav_cleanup(struct mav *s)
{
    for (int i = 0; i < 2; i++)
        mix_rx_close(&s->rx[i]);
    if (s->orx.recv)
        ndi->recv_destroy(s->orx.recv);
    free(s->fz);
    free(s->fzc);
    free(s->oy);
    free(s->oa);
    for (int i = 0; i < s->np; i++)
        audio_close(s->P[i]);
    if (s->find)
        ndi->find_destroy(s->find);
    free(s->ubuf);
    free(s->fa);
    free(s->fb);
    free(s->fo);
    free(s->black.p_data);
}
