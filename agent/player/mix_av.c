/* The mixer's program/preview thread. */
#include "mix_av.h"
#include "audio_out.h"
#include "audio_play.h"
#include "device.h"
#include "frame.h"
#include "mix_compose.h"
#include "mix_rx.h"
#include "mix_sources.h"
#include "mix_state.h"
#include "ndi_out.h"
#include "output.h"
#include "overlay_blend.h"
#include "overlay_rx.h"
#include "pacing.h"
#include "source_switch.h"
#include "status.h"
#include "uyvy.h"

void *mix_av_thread(void *arg)
{
    (void)arg;
    struct output *P[MAX_OUT], *V[MAX_OUT], *A[MAX_OUT];
    int np = 0, nv = 0, na = 0;
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->disabled)
            continue;
        if (o->mix_role == MIX_PROGRAM)
            P[np++] = A[na++] = o;
        else if (o->mix_role == MIX_PREVIEW)
            V[nv++] = A[na++] = o;
    }
    struct ndi_out *NP = &mix.ndi[0], *NV = &mix.ndi[1]; /* the NDI outputs PROGRAM and PREVIEW, if on */
    bool nout_on = NP->started || NV->started;
    bool mv_on = mix.big_on; /* the multiview's large views are made here (mix_ndi_video) */
    if (!na && !nout_on && !mv_on)
        return NULL;
    /* The plane decides the pixel format, as in receiver(); BGRA (a source with alpha) can go on any plane. Only
     * NDI outputs: UYVY, what they send. */
    bool uniform = !na || A[0]->has_uyvy || A[0]->has_nv16;
    uint8_t *ubuf = uniform ? malloc((size_t)1920 * 1080 * 2) : NULL;
    /* The crossfade (only where frames are made uniform): the old and the new program as UYVY, and their mix. */
    const size_t FSZ = (size_t)1920 * 1080 * 2;
    uint8_t *fa = uniform ? malloc(FSZ) : NULL, *fb = uniform ? malloc(FSZ) : NULL, *fo = uniform ? malloc(FSZ) : NULL;
    bool can_fade = fa && fb && fo;
    bool fading = false;
    int fade_from = -1, fade_k = 0;   /* the old program's receiver and source while fading */
    uint64_t fade_t0 = 0, fade_post = 0, prev_post = 0, prog_post = 0;
    /* Blank: a black frame on the program outputs, in their format (UYVY, else 32-bit). */
    NDIlib_video_frame_v2_t black = { .xres = 1920, .yres = 1080, .frame_rate_N = 30, .frame_rate_D = 1,
                                      .picture_aspect_ratio = 16.0f / 9.0f, .timestamp = INT64_MAX,
                                      .frame_format_type = NDIlib_frame_format_type_progressive };
    black.FourCC = uniform ? NDIlib_FourCC_video_type_UYVY : NDIlib_FourCC_video_type_BGRX;
    black.line_stride_in_bytes = uniform ? 3840 : 7680;
    black.p_data = malloc((size_t)black.line_stride_in_bytes * 1080);
    if (black.p_data) {
        if (uniform)
            uyvy_fill(black.p_data, 3840, 0, 0, 1920, 1080, 16, 128, 128);
        else
            memset(black.p_data, 0, (size_t)7680 * 1080);
    }
    bool shown_blank = false;
    /* FREEZE: the program's picture when it was frozen (for PROGRAM's NDI output, which lays the overlay over it). */
    bool shown_frozen = false, fz_ok = false;
    uint8_t *fz = NP->started || mv_on ? malloc(FSZ) : NULL, *fzc = NP->started || mv_on ? malloc(FSZ) : NULL;
    bool publish_sources = mix_sources_owner(MIX_PROGRAM) || mix_sources_owner(MIX_PREVIEW);
    int stats_ms = atoi(cfg("PINDI_STATS_SEC", "60")) * 1000;
    for (int i = 0; i < np; i++)
        if (strcasecmp(P[i]->audio_s, "off"))
            audio_info(P[i], "");
    for (int i = 0; i < nv; i++)
        audio_info(V[i], "off (preview)");

    struct mix_rx rx[2] = { { .tally = -1 }, { .tally = -1 } };
    NDIlib_find_instance_t find = NULL;
    uint64_t find_created = 0, last_list = 0, last_sources = 0, last_stats = 0, last_found = 0;
    uint64_t prog_since = 0, prev_since = 0;
    int shown_slot = -1, shown_k = 0; /* the receiver and source on the program outputs */
    int shown_vk = 0;                  /* the source on the preview outputs */
    bool prog_splash = false, prev_splash = false; /* those outputs show their splash (source lost) */
    /* Once something was on air, the program outputs never show their splash: a source that stops sending stays
     * on its last picture (prog_hold), a cut to one with none yet is black until its first. */
    bool prog_shown = false, prog_hold = false;
    /* The overlay for the NDI outputs PROGRAM and PREVIEW (and the multiview's views of them), in full (on the program displays it
     * has a plane of its own): its newest picture as UYVY and alpha, laid over each program picture while the
     * overlay is on. */
    bool want_orx = (nout_on || mv_on) && *mix.ovl;
    struct mix_rx orx = { .tally = -1 };
    uint8_t *oy = want_orx ? malloc(NDI_OUT_SZ) : NULL, *oa = want_orx ? malloc((size_t)1920 * 1080) : NULL;
    if (!oy || !oa)
        want_orx = false;
    bool ohas = false, o_noalpha_logged = false, ndi_ovl = false;
    uint64_t np_seen = 0, o_conv = 0; /* PROGRAM last had a receiver; the overlay last converted */
    unsigned o_seq = 0;               /* mix.ovl_seq as last taken */
    uint64_t behind_check = 0, behind_at = 0; /* the Pi behind: last checked, last seen */
    NDIlib_recv_instance_t behind_recv = NULL; /* whose counters behind_tot and behind_drop are */
    long long behind_tot = 0, behind_drop = 0;

    while (running) {
        uint64_t now = now_ms();
        mix_poll();
        pthread_mutex_lock(&mix.lock);
        int want_p = mix.program, want_v = mix.preview;
        bool blank = mix.blank, fade_req = mix.fade_req, ovl_on = mix.overlay && !mix.blank, frozen = mix.freeze;
        mix.fade_req = false;
        pthread_mutex_unlock(&mix.lock);
        if (want_v == want_p)
            want_v = 0;
        /* The overlay is received for PROGRAM and PREVIEW only while something receives one of them (and 10 s
         * after), or a multiview shows them: it is a full stream to decode, and converting it costs as much again. */
        bool np_live = (NP->started && __atomic_load_n(&NP->conns, __ATOMIC_RELAXED) > 0) ||
                       (NV->started && __atomic_load_n(&NV->conns, __ATOMIC_RELAXED) > 0);
        if (np_live)
            np_seen = now;
        bool orx_need = want_orx && (mv_on || (np_seen && now - np_seen < 10000));
        /* From the program display's overlay receiver while it has one (and the display can show it). */
        bool shared = want_orx && mix_ovl_out && mix_ovl_out->ov_thr_started &&
                      !__atomic_load_n(&mix_ovl_out->ov_broken, __ATOMIC_RELAXED);
        __atomic_store_n(&mix.ovl_want, shared && orx_need && ovl_on, __ATOMIC_RELAXED);
        bool show_ovl = ovl_on && ohas; /* the overlay over PROGRAM's NDI pictures */
        const uint8_t *noy = show_ovl ? oy : NULL, *noa = show_ovl ? oa : NULL;

        bool usable = nout_on || mv_on; /* NDI outputs and the multiview: always receive */
        for (int i = 0; i < na; i++) {
            pthread_mutex_lock(&A[i]->lock);
            usable |= A[i]->usable;
            pthread_mutex_unlock(&A[i]->lock);
        }
        if (!usable) { /* no monitor on any of them: receive nothing, still discover for the web UI */
            for (int s = 0; s < 2; s++)
                if (rx[s].recv) {
                    LOG("mixer: no monitor on the program and preview outputs, disconnecting %s", rx[s].src);
                    mix_rx_close(&rx[s]);
                    mix_source_state(true, rx[s].k, MS_NOTFOUND, NULL);
                }
            for (int i = 0; i < np; i++)
                audio_close(P[i]);
            mix_status(A, na, &rx[0], now);
            if (!find && !access("/run/avahi-daemon/socket", F_OK)) {
                find = mix_find_create();
                find_created = now;
            }
            if (find && now - last_sources >= 2000) {
                uint32_t count = 0;
                const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
                if (publish_sources)
                    sources_publish(srcs, count);
                mix_visible(srcs, count);
                last_sources = now;
            }
            usleep(300000);
            continue;
        }

        if (!find) {
            if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
                for (int i = 0; i < na; i++)
                    status_set(A[i], "waiting for network", "", "", "");
                usleep(100000);
                continue;
            }
            find = mix_find_create();
            find_created = last_list = now;
            if (!find) {
                LOG("mixer: cannot create finder");
                usleep(1000000);
                continue;
            }
        }

        /* Which receiver holds the program and which the preview: a cut that swaps them keeps both. */
        int ip = rx[0].k == want_p ? 0 : rx[1].k == want_p ? 1 : -1;
        int iv = !want_v ? -1 : rx[0].k == want_v && ip != 0 ? 0 : rx[1].k == want_v && ip != 1 ? 1 : -1;
        if (ip < 0)
            ip = iv == 0 ? 1 : 0;
        if (want_v && iv < 0)
            iv = 1 - ip;
        if (rx[ip].k != want_p) {
            if (rx[ip].k)
                mix_source_state(true, rx[ip].k, MS_NOTFOUND, NULL);
            mix_rx_close(&rx[ip]);
            rx[ip].k = want_p;
        }
        if (iv >= 0 && rx[iv].k != want_v) {
            if (rx[iv].k)
                mix_source_state(true, rx[iv].k, MS_NOTFOUND, NULL);
            mix_rx_close(&rx[iv]);
            rx[iv].k = want_v;
        }
        if (iv < 0 && rx[1 - ip].k) { /* program and preview are the same source: one receiver */
            mix_source_state(true, rx[1 - ip].k, MS_NOTFOUND, NULL);
            mix_rx_close(&rx[1 - ip]);
            rx[1 - ip].k = 0;
        }

        /* A cut (or a new program): the sound starts afresh on the new source; the last picture stays up until
         * the new program's first frame, at most 3 s. A receiver that already delivers is shown at once. */
        if (ip != shown_slot || want_p != shown_k) {
            for (int i = 0; i < np; i++) {
                audio_close(P[i]);
                if (strcasecmp(P[i]->audio_s, "off"))
                    audio_info(P[i], "");
                P[i]->au.extra_ms = 0;
            }
            /* A crossfade: from the old program's receiver (kept, it is now the preview's) to the new one, both
             * with a recent picture. Otherwise, or while blank, a cut. */
            int from = shown_slot;
            fading = fade_req && can_fade && !blank && from >= 0 && from != ip && rx[from].k == shown_k &&
                     rx[from].held && now - rx[from].frame <= 3000 && rx[ip].held && now - rx[ip].frame <= 3000;
            if (fading) {
                fade_from = from;
                fade_k = shown_k;
                fade_t0 = now;
                fade_post = 0;
            }
            shown_slot = ip;
            shown_k = want_p;
            prog_since = now;
            prog_hold = false;
            if (!fading && !blank && rx[ip].held) { /* a cut: on air at once (its last picture, if it stopped) */
                mix_post(P, np, &rx[ip].last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
                mix_ndi_video(NP, &rx[ip].last, NULL, noy, noa, true, now);
                prog_splash = false;
                prog_shown = true;
            } else if (!fading && !blank && prog_shown) { /* to a source with no picture yet: black until one */
                if (black.p_data)
                    for (int i = 0; i < np; i++)
                        post_frame(P[i], &black, clock_us(CLOCK_MONOTONIC));
                mix_ndi_video(NP, NULL, NULL, NULL, NULL, true, now);
            }
        }
        /* Blank: black once, the sound off; back: the program's newest picture at once. */
        if (blank != shown_blank) {
            shown_blank = blank;
            fading = false;
            for (int i = 0; i < np; i++)
                audio_close(P[i]);
            if (blank && black.p_data)
                for (int i = 0; i < np; i++)
                    post_frame(P[i], &black, clock_us(CLOCK_MONOTONIC));
            else if (!blank && rx[ip].held)
                mix_post(P, np, &rx[ip].last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
            if (blank)
                mix_ndi_video(NP, NULL, NULL, NULL, NULL, true, now); /* black */
            else if (rx[ip].held)
                mix_ndi_video(NP, &rx[ip].last, NULL, noy, noa, true, now);
            prog_shown = true;
            prog_since = now;
            prog_splash = false;
        }
        /* Freeze: the program outputs keep their picture (nothing new is posted); back: the newest at once. */
        if (frozen != shown_frozen) {
            shown_frozen = frozen;
            fz_ok = false;
            if (frozen && fz && fzc && rx[ip].held) {
                const uint8_t *u = mix_uyvy(&rx[ip].last, fzc);
                if (u) {
                    memcpy(fz, u, FSZ);
                    fz_ok = true;
                }
            }
            if (frozen && fz_ok)
                mix_ndi_video(NP, NULL, fz, noy, noa, true, now);
            else if (!blank && rx[ip].held) {
                mix_post(P, np, &rx[ip].last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
                mix_ndi_video(NP, &rx[ip].last, NULL, noy, noa, true, now);
            }
            prog_since = now;
        }
        bool prog_stale = (!rx[ip].got || now - rx[ip].frame > 3000) && now - prog_since > 3000;
        if (!blank && !frozen && !prog_splash && !prog_shown && prog_stale) { /* nothing on air yet: the splash */
            for (int i = 0; i < np; i++)
                request_splash(P[i]);
            prog_splash = true;
        }
        if (prog_shown && !blank && !frozen && prog_stale != prog_hold) {
            prog_hold = prog_stale;
            if (prog_hold)
                LOG("mixer: program %d (%s): no video%s", shown_k, mix_label(shown_k),
                    rx[ip].got ? ", its last picture held" : "");
            else
                LOG("mixer: program %d (%s): video again", shown_k, mix_label(shown_k));
        }
        /* The preview outputs: the preview's receiver, or the program's when both are the same source. */
        struct mix_rx *vr = iv >= 0 ? &rx[iv] : &rx[ip];
        if (vr->k != shown_vk) {
            shown_vk = vr->k;
            prev_since = now;
            if (vr->held && now - vr->frame <= 3000) { /* after a cut: the old program, at once */
                mix_post(V, nv, &vr->last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
                mix_ndi_video(NV, &vr->last, NULL, noy, noa, true, now);
                prev_splash = false;
            }
        }
        if (nv && !prev_splash && (!vr->got || now - vr->frame > 3000) && now - prev_since > 3000) {
            for (int i = 0; i < nv; i++)
                request_splash(V[i]);
            prev_splash = true;
        }

        /* Tally: the senders' tally lights. */
        for (int s = 0; s < 2; s++) {
            int t = s == ip && !blank ? MIX_PROGRAM : s == iv ? MIX_PREVIEW : 0;
            if (rx[s].recv && rx[s].tally != t) {
                NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM, .on_preview = t == MIX_PREVIEW };
                ndi->recv_set_tally(rx[s].recv, &tl);
                rx[s].tally = t;
            }
        }

        /* Connect what is missing (sources are looked for every 250 ms), and keep the lists fresh. */
        bool missing = (rx[ip].k && !rx[ip].recv) || (iv >= 0 && rx[iv].k && !rx[iv].recv);
        if ((missing && now - last_list >= 250) || now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            last_list = now;
            if (now - last_sources >= 2000) {
                if (publish_sources)
                    sources_publish(srcs, count);
                mix_visible(srcs, count);
                last_sources = now;
            }
            if (!missing)
                last_found = now;
            for (int s = 0; s < 2; s++) {
                struct mix_rx *r = &rx[s];
                if (!r->k || r->recv)
                    continue;
                const NDIlib_source_t *pick = mix_find(srcs, count, r->k);
                if (!pick)
                    continue;
                last_found = now;
                char name[128];
                snprintf(name, sizeof name, "PiNDI %s mixer %s", serial, s ? "B" : "A");
                NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *pick,
                                               .color_format = uniform ? mix_color(r->k)
                                                                       : NDIlib_recv_color_format_BGRX_BGRA,
                                               .bandwidth = NDIlib_recv_bandwidth_highest,
                                               .allow_video_fields = false, .p_ndi_recv_name = name };
                snprintf(r->src, sizeof r->src, "%s", pick->p_ndi_name);
                snprintf(r->url, sizeof r->url, "%s", pick->p_url_address ? pick->p_url_address : "");
                r->recv = ndi->recv_create_v3(&rc);
                if (!r->recv) {
                    LOG("mixer: cannot create receiver for %s", r->src);
                    continue;
                }
                LOG("mixer: source %d (%s): connecting to %s (%s)", r->k, mix_label(r->k), r->src, r->url);
                r->start = now;
                r->alive = now + 5000; /* grace period for the first connection */
                r->got = false;
                r->tally = -1;
                mix_source_state(true, r->k, MS_CONNECTING, NULL);
            }
            const NDIlib_source_t *opick = orx_need && !shared && !orx.recv ? mix_find_stream(srcs, count, mix.ovl, mix.ovl_ip)
                                                                 : NULL;
            if (opick) {
                char name[128];
                snprintf(name, sizeof name, "PiNDI %s mixer overlay", serial);
                NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *opick,
                                               .color_format = NDIlib_recv_color_format_BGRX_BGRA,
                                               .bandwidth = NDIlib_recv_bandwidth_highest,
                                               .allow_video_fields = false, .p_ndi_recv_name = name };
                snprintf(orx.src, sizeof orx.src, "%s", opick->p_ndi_name);
                orx.recv = ndi->recv_create_v3(&rc);
                if (orx.recv) {
                    LOG("mixer: NDI output PROGRAM: overlay: connecting to %s", orx.src);
                    orx.alive = now + 5000;
                    orx.got = false;
                    orx.tally = -1;
                }
            }
            if (missing && now - last_found > 30000 && now - find_created > 30000) {
                LOG("mixer: sources not found for 30 s, restarting discovery"); /* the network may have changed */
                ndi->find_destroy(find);
                find = NULL;
                last_found = now;
                continue;
            }
        }

        /* The program: video to the program outputs (and to the preview outputs when they show the same source),
         * sound to the program outputs. Up to 8 frames a pass, so a burst never queues. */
        NDIlib_video_frame_v2_t v;
        NDIlib_audio_frame_v3_t a;
        for (int s = 0; s < 2; s++) {
            struct mix_rx *r = &rx[s];
            if (!r->recv)
                continue;
            bool prog = s == ip;
            for (int n = 0; n < 8; n++) {
                int wait = n || !prog ? 0 : 10;
                NDIlib_frame_type_e t = ndi->recv_capture_v3(r->recv, &v, prog ? &a : NULL, NULL, (uint32_t)wait);
                uint64_t recv_us = clock_us(CLOCK_MONOTONIC);
                now = now_ms();
                if (t == NDIlib_frame_type_video && uniform && mix_fields(&v, r->k)) {
                    ndi->recv_free_video_v2(r->recv, &v);
                    mix_rx_close(r);
                    break;
                }
                if (t == NDIlib_frame_type_video) {
                    if (!r->got)
                        LOG("mixer: source %d (%s): first frame after %llu ms (%dx%d)", r->k, mix_label(r->k),
                            (unsigned long long)(now - r->start), v.xres, v.yres);
                    snprintf(r->vid, sizeof r->vid, "%dx%d %.2f fps", v.xres, v.yres,
                             v.frame_rate_D ? (double)v.frame_rate_N / v.frame_rate_D : 0.0);
                    if (prog && !blank && !fading && !frozen &&
                        (!mix.program_fps || now - prog_post >= (uint64_t)(1000 / mix.program_fps - 3))) {
                        mix_post(P, np, &v, ubuf, uniform, recv_us); /* 30 a second of 60p: every other one */
                        mix_ndi_video(NP, &v, NULL, noy, noa, false, now);
                        prog_post = now;
                    }
                    int pfps = mix_preview_fps();
                    if (r == vr && (!pfps || now - prev_post >= (uint64_t)(1000 / pfps - 3))) {
                        mix_post(V, nv, &v, ubuf, uniform, recv_us); /* 30 a second of 60p: every other one */
                        mix_ndi_video(NV, &v, NULL, noy, noa, false, now);
                        prev_post = now;
                    }
                    if (r->held) /* kept: the newest only */
                        ndi->recv_free_video_v2(r->recv, &r->last);
                    r->last = v;
                    r->held = true;
                    if (!r->got || now - r->frame > 3000)
                        mix_source_state(true, r->k, MS_LIVE, r->vid);
                    r->got = true;
                    r->frame = r->alive = now;
                    if (prog && !blank && !frozen && !fading)
                        prog_shown = true;
                    if (prog)
                        prog_splash = false;
                    if (r == vr)
                        prev_splash = false;
                } else if (t == NDIlib_frame_type_audio) {
                    for (int i = 0; i < np && !blank; i++)
                        if (strcasecmp(P[i]->audio_s, "off"))
                            audio_play(P[i], &a);
                    if (!blank)
                        ndi_out_audio(NP, &a);
                    ndi->recv_free_audio_v3(r->recv, &a);
                } else if (t == NDIlib_frame_type_error) {
                    r->alive = 0;
                    break;
                } else if (t == NDIlib_frame_type_none) {
                    break;
                }
            }
        }
        if (!rx[ip].recv)
            usleep(10000); /* nothing to wait on */

        /* The crossfade: the old program's newest picture mixed into the new one's, at most every 16 ms. Ends
         * after fade_ms, or as a cut when the old one goes away. */
        if (fading) {
            uint64_t el = now - fade_t0;
            bool gone = fade_from < 0 || rx[fade_from].k != fade_k || !rx[fade_from].held || !rx[ip].held;
            if (gone || el >= (uint64_t)mix.fade_ms) {
                fading = false;
                if (!blank && rx[ip].held) {
                    mix_post(P, np, &rx[ip].last, ubuf, uniform, clock_us(CLOCK_MONOTONIC));
                    mix_ndi_video(NP, &rx[ip].last, NULL, noy, noa, true, now);
                }
            } else if (now - fade_post >= (uint64_t)(mix.program_fps ? 1000 / mix.program_fps - 3 : 16)) {
                const uint8_t *a = mix_uyvy(&rx[fade_from].last, fa), *b = mix_uyvy(&rx[ip].last, fb);
                if (a && b) {
                    mix_blend(a, b, fo, FSZ, (int)(el * 256 / (uint64_t)mix.fade_ms));
                    NDIlib_video_frame_v2_t f = rx[ip].last;
                    f.xres = 1920;
                    f.yres = 1080;
                    f.FourCC = NDIlib_FourCC_video_type_UYVY;
                    f.line_stride_in_bytes = 3840;
                    f.picture_aspect_ratio = 16.0f / 9.0f;
                    f.frame_format_type = NDIlib_frame_format_type_progressive;
                    f.p_data = fo;
                    f.p_metadata = NULL;
                    for (int i = 0; i < np; i++)
                        post_frame(P[i], &f, clock_us(CLOCK_MONOTONIC));
                    mix_ndi_video(NP, NULL, fo, noy, noa, false, now);
                    fade_post = now;
                } else {
                    fading = false; /* a picture that can't be mixed: a cut */
                }
            }
        }

        /* The overlay for PROGRAM's NDI output: its newest picture; PROGRAM again when it changes, or when the
         * overlay goes on or off. */
        if (orx.recv && (!orx_need || shared)) {
            LOG("mixer: NDI output PROGRAM: %s, disconnecting the overlay %s",
                shared ? "the overlay from the program display" : "no one receives it", orx.src);
            ndi->recv_destroy(orx.recv);
            orx.recv = NULL;
            ohas = ndi_ovl = false;
        }
        bool fresh = false;
        if (shared && orx_need) { /* the display's newest picture, when it has a new one (never waited for) */
            unsigned seq = __atomic_load_n(&mix.ovl_seq, __ATOMIC_ACQUIRE);
            if (seq != o_seq && !pthread_mutex_trylock(&mix.ovl_lock)) {
                o_seq = mix.ovl_seq;
                if (mix.ovl_has) { /* taken by swapping buffers, not copied (6 MB): mv_ovl_take fills them anew */
                    uint8_t *t = oy;
                    oy = mix.ovl_y;
                    mix.ovl_y = t;
                    t = oa;
                    oa = mix.ovl_a;
                    mix.ovl_a = t;
                }
                ohas = fresh = mix.ovl_has;
                pthread_mutex_unlock(&mix.ovl_lock);
            }
        } else if (shared) {
            ohas = ndi_ovl = false;
        }
        if (orx.recv) {
            for (int n = 0; n < 4; n++) {
                NDIlib_frame_type_e t = ndi->recv_capture_v3(orx.recv, &v, NULL, NULL, 0);
                if (t == NDIlib_frame_type_video) {
                    if (!orx.got)
                        LOG("mixer: NDI output PROGRAM: overlay %s, first picture (%dx%d)", orx.src, v.xres, v.yres);
                    orx.got = true;
                    orx.frame = now;
                    /* Converted only while shown and received, at most 30 times a second. */
                    if (ovl_on && (np_live || mv_on) && (!ohas || now - o_conv >= (uint64_t)mix_ovl_ms())) {
                        if (mv_ovl_take(&v, oy, oa, 1920, 1080)) {
                            ohas = fresh = true;
                            o_conv = now;
                        } else if (!o_noalpha_logged) {
                            LOG("mixer: NDI output PROGRAM: the overlay %s has no alpha channel: not shown", orx.src);
                            o_noalpha_logged = true;
                        }
                    }
                    ndi->recv_free_video_v2(orx.recv, &v);
                } else if (t == NDIlib_frame_type_error) {
                    orx.alive = 0;
                    break;
                } else if (t == NDIlib_frame_type_none) {
                    break;
                }
            }
            int t = ovl_on ? MIX_PROGRAM : 0;
            if (orx.tally != t) {
                NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM };
                ndi->recv_set_tally(orx.recv, &tl);
                orx.tally = t;
            }
            if (ndi->recv_get_no_connections(orx.recv) > 0)
                orx.alive = now;
            if (now > orx.alive && now - orx.alive > 3000) {
                LOG("mixer: NDI output PROGRAM: overlay %s lost", orx.src);
                ndi->recv_destroy(orx.recv);
                orx.recv = NULL;
                ohas = false;
            }
        }
        if (orx.recv || (shared && orx_need)) {
            if (!ovl_on)
                ohas = false; /* stale once it goes on again: wait for a new picture */
            bool shown = ovl_on && ohas;
            if ((fresh || shown != ndi_ovl) && !blank && !fading && frozen && fz_ok)
                mix_ndi_video(NP, NULL, fz, shown ? oy : NULL, shown ? oa : NULL, shown != ndi_ovl, now);
            else if ((fresh || shown != ndi_ovl) && !blank && !fading && !frozen && rx[ip].held &&
                     now - rx[ip].frame <= 3000)
                mix_ndi_video(NP, &rx[ip].last, NULL, shown ? oy : NULL, shown ? oa : NULL, shown != ndi_ovl, now);
            if ((fresh || shown != ndi_ovl) && vr->held && now - vr->frame <= 3000) /* PREVIEW has it too */
                mix_ndi_video(NV, &vr->last, NULL, shown ? oy : NULL, shown ? oa : NULL, shown != ndi_ovl, now);
            ndi_ovl = shown;
        }

        /* Lost sources: no connection for 3 s. The receiver is made again once discovery lists it. */
        for (int s = 0; s < 2; s++) {
            struct mix_rx *r = &rx[s];
            if (!r->recv)
                continue;
            int conns = ndi->recv_get_no_connections(r->recv);
            if (conns > 0 && now > r->alive)
                r->alive = now;
            if (r->got && now - r->frame > 3000)
                mix_source_state(true, r->k, MS_NOVIDEO, NULL);
            if (now > r->alive && now - r->alive > 3000) {
                LOG("mixer: source %d (%s): lost %s", r->k, mix_label(r->k), r->src);
                mix_rx_close(r);
                mix_source_state(true, r->k, MS_NOTFOUND, NULL);
            }
        }
        if (np) {
            for (int i = 0; i < np; i++)
                if (!blank && strcasecmp(P[i]->audio_s, "off") && rx[ip].got &&
                    P[i]->au.last_frame + 3000 < now && now - prog_since > 3000 && P[i]->au.pcm) {
                    audio_close(P[i]);
                    audio_info(P[i], "no audio in this stream");
                }
            mix_status(P, np, &rx[ip], now);
        }
        if (nv)
            mix_status(V, nv, vr, now);

        /* Behind: the program's receiver dropping frames (the CPU can't keep up), or memory short. The preview,
         * the multiview's small views and the overlay for NDI PROGRAM then come fewer a second, until 30 s
         * without either. */
        if (now - behind_check >= 2000) {
            behind_check = now;
            long long tot = 0, drop = 0;
            if (rx[ip].recv) {
                NDIlib_recv_performance_t total, dropped;
                ndi->recv_get_performance(rx[ip].recv, &total, &dropped);
                tot = total.video_frames;
                drop = dropped.video_frames;
            }
            bool same = rx[ip].recv && rx[ip].recv == behind_recv; /* its counters, since the last check */
            long long dt = same ? tot - behind_tot : 0, dd = same ? drop - behind_drop : 0;
            behind_recv = rx[ip].recv;
            behind_tot = tot;
            behind_drop = drop;
            long avail = mem_available_mb();
            bool now_behind = (dd > 2 && dd * 20 > dt) || (avail >= 0 && avail < 100);
            if (now_behind)
                behind_at = now;
            bool behind = mix_is_behind() ? now - behind_at < 30000 : now_behind;
            if (behind != mix_is_behind()) {
                __atomic_store_n(&mix.behind, behind, __ATOMIC_RELAXED);
                mix.ndi[1].max_fps = mix_preview_fps();
                if (behind)
                    LOG("mixer: the Pi is behind (%lld of %lld program frames dropped, %ld MB available): the "
                        "preview and the multiview slowed down", dd, dt, avail);
                else
                    LOG("mixer: caught up: the preview and the multiview at full rate again");
                mix_publish();
            }
        }

        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            for (int s = 0; s < 2; s++) {
                if (!rx[s].recv)
                    continue;
                NDIlib_recv_performance_t total, dropped;
                ndi->recv_get_performance(rx[s].recv, &total, &dropped);
                LOG("mixer: %s %s: video frames %lld received, %lld dropped", s == ip ? "program" : "preview",
                    rx[s].src, (long long)total.video_frames, (long long)dropped.video_frames);
            }
            last_stats = now;
        }
    }
    for (int s = 0; s < 2; s++)
        mix_rx_close(&rx[s]);
    if (orx.recv)
        ndi->recv_destroy(orx.recv);
    free(fz);
    free(fzc);
    free(oy);
    free(oa);
    for (int i = 0; i < np; i++)
        audio_close(P[i]);
    if (find)
        ndi->find_destroy(find);
    free(ubuf);
    free(fa);
    free(fb);
    free(fo);
    free(black.p_data);
    return NULL;
}
