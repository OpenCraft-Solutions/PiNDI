/* The mixer's settings, and starting it. */
#include "mixer_start.h"
#include "deck_thread.h"
#include "device.h"
#include "mix_av.h"
#include "mix_keys.h"
#include "mix_state.h"
#include "multiview.h"
#include "ndi_out.h"
#include "output.h"
#include "overlay_rx.h"
#include "swdec.h"

/* After configure_output() on every output: mixer mode's settings and each output's role. */
void configure_mixer(void)
{
    mix.on = !strcmp(cfg("PINDI_MIXER", "0"), "1");
    int nsrc = 0, first = 0, second = 0;
    for (int k = 1; k <= MIX_SRC; k++) {
        char key[48];
        snprintf(key, sizeof key, "PINDI_MIXER_SRC%d", k);
        const char *s = cfg(key, "");
        if (!*s)
            continue;
        mix.src[k - 1].set = true;
        snprintf(mix.src[k - 1].stream, sizeof mix.src[k - 1].stream, "%s", s);
        snprintf(key, sizeof key, "PINDI_MIXER_SRC%d_IP", k);
        snprintf(mix.src[k - 1].ip, sizeof mix.src[k - 1].ip, "%s", cfg(key, ""));
        snprintf(key, sizeof key, "PINDI_MIXER_SRC%d_LABEL", k);
        snprintf(mix.src[k - 1].label, sizeof mix.src[k - 1].label, "%s", cfg(key, ""));
        nsrc++;
        if (!first)
            first = k;
        else if (!second)
            second = k;
    }
    snprintf(mix.ovl, sizeof mix.ovl, "%s", cfg("PINDI_MIXER_OVERLAY", ""));
    snprintf(mix.ovl_ip, sizeof mix.ovl_ip, "%s", cfg("PINDI_MIXER_OVERLAY_IP", ""));
    int roles = 0;
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        const char *r = ocfg(o->n, "MIXER", "");
        o->mix_role = MIX_NONE;
        for (int j = MIX_PROGRAM; j <= MIX_MULTIVIEW && mix.on && !o->disabled; j++)
            if (!strcasecmp(r, mix_role_names[j]))
                o->mix_role = j;
        roles += o->mix_role != MIX_NONE;
    }
    /* The NDI outputs (PINDI_MIXER_NDI_PROGRAM, _PREVIEW, _MULTIVIEW: on unless 0). */
    static const char *const ndi_names[3] = { "PROGRAM", "PREVIEW", "MULTIVIEW" };
    int nndi = 0;
    for (int i = 0; i < 3; i++) {
        if (mix.ndi[i].started)
            continue;
        char key[48];
        snprintf(key, sizeof key, "PINDI_MIXER_NDI_%s", ndi_names[i]);
        snprintf(mix.ndi[i].name, sizeof mix.ndi[i].name, "%s", ndi_names[i]);
        mix.ndi[i].on = mix.on && strcmp(cfg(key, "1"), "0");
        nndi += mix.ndi[i].on;
    }
    if (mix.on && (!nsrc || (!roles && !nndi))) {
        LOG("mixer: on, but %s: mixer off", !nsrc ? "no sources are set up"
                                                  : "no output has a mixer role and the NDI outputs are off");
        for (int i = 0; i < 3; i++)
            mix.ndi[i].on = false;
        mix.on = false;
        for (int i = 0; i < nout; i++)
            outs[i].mix_role = MIX_NONE;
    }
    if (!mix.on)
        return;
    mix.program = first;
    mix.preview = second ? second : first;
    mix.overlay = false;
    mix.blank = false;
    mix.freeze = false;
    mix.fade_ms = atoi(cfg("PINDI_MIXER_FADE_MS", "1000"));
    if (mix.fade_ms < 0 || mix.fade_ms > 5000)
        mix.fade_ms = 1000;
    /* The preview and the multiview's small views are for the operator: fewer pictures a second, less work. */
    mix.preview_fps = atoi(cfg("PINDI_MIXER_PREVIEW_FPS", "30"));
    if (mix.preview_fps < 0 || mix.preview_fps > 60)
        mix.preview_fps = 30;
    /* The program (its screens and NDI PROGRAM): as received (0), or at most 30 a second: a 60p source then
     * costs half to show, blend and compress. (PINDI_MIXER_NDI_PROGRAM_FPS: its first name, NDI PROGRAM only.) */
    mix.program_fps = atoi(cfg("PINDI_MIXER_PROGRAM_FPS", cfg("PINDI_MIXER_NDI_PROGRAM_FPS", "0")));
    if (mix.program_fps < 0 || mix.program_fps > 60)
        mix.program_fps = 0;
    mix.thumb_fps = atoi(cfg("PINDI_MIXER_THUMB_FPS", "15"));
    if (mix.thumb_fps < 1 || mix.thumb_fps > MV_FPS)
        mix.thumb_fps = 15;
    bool mv_any = mix.ndi[2].on; /* a multiview: it shows NDI PROGRAM's picture, the overlay in it */
    for (int i = 0; i < nout; i++)
        mv_any |= !outs[i].disabled && outs[i].mix_role == MIX_MULTIVIEW;
    mix.composed = strcmp(cfg("PINDI_MIXER_COMPOSE", on_pi() ? "0" : "1"), "0") != 0;
    for (int i = 0; i < nout; i++) /* composed pictures are UYVY */
        if (outs[i].mix_role == MIX_PROGRAM || outs[i].mix_role == MIX_PREVIEW)
            mix.composed &= outs[i].has_uyvy || outs[i].has_nv16;
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->mix_role == MIX_NONE)
            continue;
        /* The mixer decides what these show: their own stream settings are not used. Program and preview have the
         * lowest delay (the room hears the sound live); a display without video stays on. */
        o->low_delay = true;
        o->pacing = false;
        o->standby_min = 0;
        o->backup[0] = 0;
        if (o->mix_role == MIX_PROGRAM && *mix.ovl && !mix.composed) {
            snprintf(o->ov_target, sizeof o->ov_target, "%s", mix.ovl);
            snprintf(o->ov_ip, sizeof o->ov_ip, "%s", mix.ovl_ip);
            if (!mix_ovl_out && !o->disabled && (mix.ndi[0].on || mv_any)) {
                mix.ovl_y = malloc(NDI_OUT_SZ);
                mix.ovl_a = malloc((size_t)1920 * 1080);
                if (mix.ovl_y && mix.ovl_a)
                    mix_ovl_out = o;
            }
        } else if (o->mix_role != MIX_PROGRAM || mix.composed) {
            o->ov_target[0] = 0; /* the overlay goes on program only, or is in the pictures */
        }
        snprintf(o->target, sizeof o->target, "%s", o->mix_role == MIX_MULTIVIEW ? "Multiview" : mix.src[first - 1].stream);
        o->source_ip[0] = 0;
        LOG("output %d: mixer %s%s%s", o->n, mix_role_names[o->mix_role],
            o->mix_role == MIX_PROGRAM && *mix.ovl ? ", overlay " : "", o->mix_role == MIX_PROGRAM ? mix.ovl : "");
    }
    for (int k = 1; k <= MIX_SRC; k++)
        if (mix.src[k - 1].set)
            LOG("mixer: source %d: %s%s%s%s%s", k, mix.src[k - 1].stream, *mix.src[k - 1].ip ? " from " : "",
                mix.src[k - 1].ip, *mix.src[k - 1].label ? " - " : "", mix.src[k - 1].label);
    mix_restore();
    pthread_mutex_lock(&mix.lock);
    bool g = mix.overlay && !mix.blank;
    mix.fade_req = false; /* nothing to fade from yet */
    pthread_mutex_unlock(&mix.lock);
    mix_overlay_apply(g);
    mix_publish();
}

void mix_start(void)
{
    if (!mix.on)
        return;
    bool av = false, mv = false;
    for (int i = 0; i < nout; i++) {
        av |= outs[i].mix_role == MIX_PROGRAM || outs[i].mix_role == MIX_PREVIEW;
        mv |= outs[i].mix_role == MIX_MULTIVIEW;
    }
    for (int i = 0; i < 3; i++) /* before the threads that feed them */
        ndi_out_start(&mix.ndi[i]);
    av |= mix.ndi[0].started || mix.ndi[1].started;
    mv |= mix.ndi[2].started;
    for (int i = 0; i < 2 && mix.composed && av; i++)
        if (!mix.ndi[i].mvb && !(mix.ndi[i].mvb = malloc(NDI_OUT_SZ)))
            mix.composed = false;
    if (mv && !mix.big_on) { /* the large views come from the program and preview thread */
        for (int i = 0; i < 2; i++) {
            mix.big[i] = malloc((size_t)MIX_BIG_W * MIX_BIG_H * 2);
            if (!mix.ndi[i].mvb)
                mix.ndi[i].mvb = malloc(NDI_OUT_SZ);
        }
        mix.big_on = mix.big[0] && mix.big[1] && mix.ndi[0].mvb && mix.ndi[1].mvb;
        av |= mix.big_on;
    }
    mix_publish();
    if (av && !mix.av_started && !pthread_create(&mix.av_thr, NULL, mix_av_thread, NULL))
        mix.av_started = true;
    if (mv && !mix.mv_started && !pthread_create(&mix.mv_thr, NULL, mix_mv_thread, NULL))
        mix.mv_started = true;
    if (strcmp(cfg("PINDI_MIXER_DECK", "1"), "0") && !mix.deck_started &&
        !pthread_create(&mix.deck_thr, NULL, mix_deck_thread, NULL))
        mix.deck_started = true;
    if (strcmp(cfg("PINDI_MIXER_KEYBOARD", "1"), "0") && !mix.keys_started &&
        !pthread_create(&mix.keys_thr, NULL, mix_keys_thread, NULL))
        mix.keys_started = true;
}
