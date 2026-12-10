/* The crossfade: the old program's newest picture mixed into the new one's, at most every 16 ms. Ends
 * after fade_ms, or as a cut when the old one goes away. */
#include "mav.h"
#include "frame.h"
#include "mix_compose.h"
#include "mix_state.h"
#include "pacing.h"

/* One mixed picture to the program outputs. False: a picture that can't be mixed. */
static bool mav_fade_post(struct mav *s, uint64_t now, uint64_t el)
{
    struct mix_rx *p = &s->rx[s->ip];
    const uint8_t *a = mix_uyvy(&s->rx[s->fade_from].last, s->fa), *b = mix_uyvy(&p->last, s->fb);
    if (!a || !b)
        return false;
    mix_blend(a, b, s->fo, MAV_FSZ, (int)(el * 256 / (uint64_t)mix.fade_ms));
    NDIlib_video_frame_v2_t f = p->last;
    f.xres = 1920;
    f.yres = 1080;
    f.FourCC = NDIlib_FourCC_video_type_UYVY;
    f.line_stride_in_bytes = 3840;
    f.picture_aspect_ratio = 16.0f / 9.0f;
    f.frame_format_type = NDIlib_frame_format_type_progressive;
    f.p_data = s->fo;
    f.p_metadata = NULL;
    for (int i = 0; i < s->np; i++)
        post_frame(s->P[i], &f, clock_us(CLOCK_MONOTONIC));
    mix_ndi_video(s->NP, NULL, s->fo, s->noy, s->noa, false, now);
    s->fade_post = now;
    return true;
}

void mav_fade(struct mav *s, uint64_t now)
{
    if (!s->fading)
        return;
    struct mix_rx *p = &s->rx[s->ip];
    uint64_t el = now - s->fade_t0;
    bool gone = s->fade_from < 0 || s->rx[s->fade_from].k != s->fade_k || !s->rx[s->fade_from].held || !p->held;
    if (gone || el >= (uint64_t)mix.fade_ms) {
        s->fading = false;
        if (!s->blank && p->held) {
            mix_post(s->P, s->np, &p->last, s->ubuf, s->uniform, clock_us(CLOCK_MONOTONIC));
            mix_ndi_video(s->NP, &p->last, NULL, s->noy, s->noa, true, now);
        }
    } else if (now - s->fade_post >= (uint64_t)(mix.program_fps ? 1000 / mix.program_fps - 3 : 16)) {
        if (!mav_fade_post(s, now, el))
            s->fading = false; /* a picture that can't be mixed: a cut */
    }
}
