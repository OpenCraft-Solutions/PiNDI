/* The program: video to the program outputs (and to the preview outputs when they show the same source),
 * sound to the program outputs. Up to 8 frames a pass, so a burst never queues. */
#include "mav.h"
#include "audio_play.h"
#include "mix_compose.h"
#include "mix_sources.h"
#include "mix_state.h"
#include "ndi_out.h"
#include "pacing.h"

static void mav_video(struct mav *s, struct mix_rx *r, bool prog, NDIlib_video_frame_v2_t *v, uint64_t recv_us,
                     uint64_t now)
{
    if (!r->got)
        LOG("mixer: source %d (%s): first frame after %llu ms (%dx%d)", r->k, mix_label(r->k),
            (unsigned long long)(now - r->start), v->xres, v->yres);
    snprintf(r->vid, sizeof r->vid, "%dx%d %.2f fps", v->xres, v->yres,
             v->frame_rate_D ? (double)v->frame_rate_N / v->frame_rate_D : 0.0);
    /* Limited by the sender's clock, not ours: pictures that come in a bunch (a busy CPU) are all still on time. */
    uint64_t ft = v->timestamp > 0 && v->timestamp != INT64_MAX ? (uint64_t)v->timestamp / 10000 : now;
    if (prog && !s->blank && !s->fading && !s->frozen && rate_due(&s->prog_due, ft, mix.program_fps)) {
        mix_post(s->P, s->np, v, s->ubuf, s->uniform, recv_us); /* 30 a second of 60p: every other one */
        mix_ndi_video(s->NP, v, NULL, s->noy, s->noa, false, now);
    }
    if (r == s->vr && rate_due(&s->prev_due, ft, mix_preview_fps())) {
        mix_post(s->V, s->nv, v, s->ubuf, s->uniform, recv_us); /* 30 a second of 60p: every other one */
        mix_ndi_video(s->NV, v, NULL, s->noy, s->noa, false, now);
    }
    if (r->held) /* kept: the newest only */
        ndi->recv_free_video_v2(r->recv, &r->last);
    r->last = *v;
    r->held = true;
    if (!r->got || now - r->frame > 3000)
        mix_source_state(true, r->k, MS_LIVE, r->vid);
    r->got = true;
    r->frame = r->alive = now;
    if (prog && !s->blank && !s->frozen && !s->fading)
        s->prog_shown = true;
    if (prog)
        s->prog_splash = false;
    if (r == s->vr)
        s->prev_splash = false;
}

static void mav_audio(struct mav *s, struct mix_rx *r, NDIlib_audio_frame_v3_t *a)
{
    for (int i = 0; i < s->np && !s->blank; i++)
        if (strcasecmp(s->P[i]->audio_s, "off"))
            audio_play(s->P[i], a);
    if (!s->blank)
        ndi_out_audio(s->NP, a);
    ndi->recv_free_audio_v3(r->recv, a);
}

static void mav_capture_rx(struct mav *s, struct mix_rx *r, bool prog, uint64_t *now)
{
    NDIlib_video_frame_v2_t v;
    NDIlib_audio_frame_v3_t a;
    for (int n = 0; n < 8; n++) {
        int wait = n || !prog ? 0 : 10;
        NDIlib_frame_type_e t = ndi->recv_capture_v3(r->recv, &v, prog ? &a : NULL, NULL, (uint32_t)wait);
        uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
        *now = now_ms();
        if (t == NDIlib_frame_type_video && s->uniform && mix_fields(&v, r->k)) {
            ndi->recv_free_video_v2(r->recv, &v);
            mix_rx_close(r);
            break;
        }
        if (t == NDIlib_frame_type_video) {
            mav_video(s, r, prog, &v, recv_us, *now);
        } else if (t == NDIlib_frame_type_audio) {
            mav_audio(s, r, &a);
        } else if (t == NDIlib_frame_type_error) {
            r->alive = 0;
            break;
        } else if (t == NDIlib_frame_type_none) {
            break;
        }
    }
}

void mav_capture(struct mav *s, uint64_t *now)
{
    for (int i = 0; i < 2; i++)
        if (s->rx[i].recv)
            mav_capture_rx(s, &s->rx[i], i == s->ip, now);
    if (!s->rx[s->ip].recv)
        usleep(10000); /* nothing to wait on */
}
