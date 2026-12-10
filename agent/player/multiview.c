/* The multiview: its thread and views. */
#include "multiview.h"
#include "audio_out.h"
#include "device.h"
#include "frame.h"
#include "mix_compose.h"
#include "mix_rx.h"
#include "mix_sources.h"
#include "mix_state.h"
#include "mv_text.h"
#include "ndi_out.h"
#include "output.h"
#include "pacing.h"
#include "source_switch.h"
#include "status.h"
#include "text.h"
#include "uyvy.h"

#include <ft2build.h>
#include FT_FREETYPE_H

#define MV_VIEWS (2 + MIX_SRC)          /* 0: preview, 1: program, 2..: source 1.. */

/* A low-bandwidth receiver per source. */
struct mv_rx {
    NDIlib_recv_instance_t recv;
    char src[256];
    NDIlib_video_frame_v2_t last; /* the newest picture, held until the next (when held) */
    bool held, new_tile; /* new_tile: not yet in its small view */
    bool got;
    uint64_t start, alive, frame;
    int tally; /* -1: not told yet */
    int lvl;   /* MS_* as published */
};

/* The multiview's receiver r closed, with the picture it holds. */
static void mv_rx_close(struct mv_rx *r)
{
    if (r->held)
        ndi->recv_free_video_v2(r->recv, &r->last);
    r->held = false;
    ndi->recv_destroy(r->recv);
    r->recv = NULL;
}

void *mix_mv_thread(void *arg)
{
    (void)arg;
    struct output *M[MAX_OUT];
    int nm = 0;
    for (int i = 0; i < nout; i++)
        if (!outs[i].disabled && outs[i].mix_role == MIX_MULTIVIEW)
            M[nm++] = &outs[i];
    struct ndi_out *NM = &mix.ndi[2]; /* the NDI output MULTIVIEW, if on */
    if (!nm && !NM->started)
        return NULL;
    uint8_t *cv = malloc((size_t)MV_W * MV_H * 2);
    struct mv_view vw[MV_VIEWS];
    memset(vw, 0, sizeof vw);
    for (int i = 0; i < MV_VIEWS; i++) {
        vw[i].w = i < 2 ? MV_W / 2 : MV_W / 5;
        vw[i].h = i < 2 ? MV_H / 2 : MV_H / 4;
        vw[i].x = i < 2 ? i * MV_W / 2 : ((i - 2) % 5) * MV_W / 5;
        vw[i].y = i < 2 ? 0 : MV_H / 2 + ((i - 2) / 5) * MV_H / 4;
        vw[i].k = i < 2 ? 0 : i - 1;
        vw[i].px = malloc((size_t)vw[i].w * vw[i].h * 2);
        if (vw[i].px)
            uyvy_fill(vw[i].px, vw[i].w * 2, 0, 0, vw[i].w, vw[i].h, MV_Y_EMPTY, 128, 128);
        vw[i].dirty = true;
    }
    bool ok = cv != NULL;
    for (int i = 0; i < MV_VIEWS; i++)
        ok &= vw[i].px != NULL;
    FT_Library lib = NULL;
    FT_Face face_mv = NULL;
    if (ok && (FT_Init_FreeType(&lib) ||
               FT_New_Face(lib, cfg("PINDI_FONT", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"), 0, &face_mv))) {
        LOG("mixer: multiview: font not available, no labels");
        face_mv = NULL;
    }
    if (cv)
        uyvy_fill(cv, MV_W * 2, 0, 0, MV_W, MV_H, MV_Y_BLACK, 128, 128);
    bool publish_sources = mix_sources_owner(MIX_MULTIVIEW);
    for (int i = 0; i < nm; i++) {
        snprintf(M[i]->target, sizeof M[i]->target, "Multiview");
        audio_info(M[i], "off (multiview)");
    }

    struct mv_rx rx[MIX_SRC];
    memset(rx, 0, sizeof rx);
    for (int k = 0; k < MIX_SRC; k++)
        rx[k].tally = -1;
    unsigned big_seq[2] = { 0, 0 }; /* mix.big_seq as last taken */
    NDIlib_find_instance_t find = NULL;
    uint64_t find_created = 0, last_list = 0, last_sources = 0, next_tick = 0, next_tiles = 0, last_post = 0,
             last_found = 0;
    bool was_usable = false;

    while (running && ok) {
        uint64_t now = now_ms();
        mix_poll();
        pthread_mutex_lock(&mix.lock);
        int prog = mix.program, prev = mix.preview;
        bool blank = mix.blank, ovl = mix.overlay && !mix.blank, frozen = mix.freeze;
        pthread_mutex_unlock(&mix.lock);

        bool usable = NM->started; /* the NDI output: always drawn */
        for (int i = 0; i < nm; i++) {
            pthread_mutex_lock(&M[i]->lock);
            bool u = M[i]->usable;
            pthread_mutex_unlock(&M[i]->lock);
            usable |= u;
            status_set(M[i], u ? "playing" : "no monitor", u ? "Multiview" : "", "", u ? "1920x1080, 30 fps" : "");
        }
        if (!usable) { /* no monitor: receive nothing (the sources' list is still kept for the web UI) */
            for (int k = 0; k < MIX_SRC; k++)
                if (rx[k].recv) {
                    mv_rx_close(&rx[k]);
                    rx[k].lvl = MS_NOTFOUND;
                    mix_source_state(false, k + 1, MS_NOTFOUND, NULL);
                }
            if (publish_sources && !find && !access("/run/avahi-daemon/socket", F_OK)) {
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
            was_usable = false;
            usleep(300000);
            continue;
        }
        if (!was_usable) { /* a monitor came: everything onto the canvas again */
            for (int i = 0; i < MV_VIEWS; i++)
                vw[i].sig[0] = 0;
            last_post = 0;
            was_usable = true;
        }

        if (!find) {
            if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
                usleep(100000);
                continue;
            }
            find = mix_find_create();
            find_created = last_list = last_found = now;
            if (!find) {
                LOG("mixer: multiview: cannot create finder");
                usleep(1000000);
                continue;
            }
        }

        /* Connect the sources not connected yet (looked for every 500 ms), keep the web UI's list fresh. */
        bool missing = false;
        for (int k = 0; k < MIX_SRC; k++)
            missing |= mix.src[k].set && !rx[k].recv;
        if ((missing && now - last_list >= 500) || now - last_sources >= 2000) {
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
            for (int k = 0; k < MIX_SRC; k++) {
                struct mv_rx *r = &rx[k];
                if (!mix.src[k].set || r->recv)
                    continue;
                const NDIlib_source_t *pick = mix_find(srcs, count, k + 1);
                if (!pick)
                    continue;
                last_found = now;
                char name[128];
                snprintf(name, sizeof name, "PiNDI %s multiview %d", serial, k + 1);
                NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *pick, .color_format = mix_color(k + 1),
                                               .bandwidth = NDIlib_recv_bandwidth_lowest,
                                               .allow_video_fields = false, .p_ndi_recv_name = name };
                r->recv = ndi->recv_create_v3(&rc);
                if (!r->recv)
                    continue;
                snprintf(r->src, sizeof r->src, "%s", pick->p_ndi_name);
                LOG("mixer: multiview: source %d (%s): connecting to %s", k + 1, mix_label(k + 1), r->src);
                r->start = now;
                r->alive = now + 5000;
                r->got = false;
                r->tally = -1;
                r->lvl = MS_CONNECTING;
                mix_source_state(false, k + 1, MS_CONNECTING, NULL);
            }
            if (missing && now - last_found > 30000 && now - find_created > 30000) {
                ndi->find_destroy(find); /* nothing for a while: in case the network changed */
                find = NULL;
                continue;
            }
        }

        /* The large views: labelled with the preview and program; their pictures are NDI PREVIEW's and PROGRAM's
         * (mix_ndi_video), taken below. */
        vw[0].k = prev;
        vw[1].k = prog;

        /* Sources on air as the overlay (the same stream also set up as a source): program tally while they are. */
        bool on_ovl[MIX_SRC] = { false };
        for (int k = 0; k < MIX_SRC && ovl && *mix.ovl; k++)
            on_ovl[k] = mix.src[k].set && !strcasecmp(mix.src[k].stream, mix.ovl) &&
                        (!*mix.ovl_ip || !*mix.src[k].ip || !strcmp(mix.src[k].ip, mix.ovl_ip));

        /* New pictures: the newest of each source kept, for the drawing below. Tally to the senders. */
        for (int k = 0; k < MIX_SRC; k++) {
            struct mv_rx *r = &rx[k];
            if (!r->recv)
                continue;
            int t = (k + 1 == prog && !blank) || on_ovl[k] ? MIX_PROGRAM : k + 1 == prev ? MIX_PREVIEW : 0;
            if (r->tally != t) {
                NDIlib_tally_t tl = { .on_program = t == MIX_PROGRAM, .on_preview = t == MIX_PREVIEW };
                ndi->recv_set_tally(r->recv, &tl);
                r->tally = t;
            }
            for (int n = 0; n < 4; n++) {
                NDIlib_video_frame_v2_t v;
                NDIlib_frame_type_e ft = ndi->recv_capture_v3(r->recv, &v, NULL, NULL, 0);
                if (ft == NDIlib_frame_type_error) {
                    r->alive = 0;
                    break;
                }
                if (ft != NDIlib_frame_type_video) {
                    if (ft == NDIlib_frame_type_none)
                        break;
                    continue;
                }
                if (mix_fields(&v, k + 1)) {
                    ndi->recv_free_video_v2(r->recv, &v);
                    mv_rx_close(r);
                    break;
                }
                if (!r->got)
                    LOG("mixer: multiview: source %d: first frame after %llu ms (%dx%d)", k + 1,
                        (unsigned long long)(now - r->start), v.xres, v.yres);
                if (r->held)
                    ndi->recv_free_video_v2(r->recv, &r->last);
                r->last = v;
                r->held = r->new_tile = true;
                r->got = true;
                r->frame = r->alive = now;
            }
            int conns = ndi->recv_get_no_connections(r->recv);
            if (conns > 0 && now > r->alive)
                r->alive = now;
            if (r->got && now - r->frame > 3000 && r->lvl != MS_NOVIDEO) {
                r->lvl = MS_NOVIDEO;
                mix_source_state(false, k + 1, MS_NOVIDEO, NULL);
            }
            if (now > r->alive && now - r->alive > 3000) {
                LOG("mixer: multiview: source %d: lost %s", k + 1, r->src);
                mv_rx_close(r);
                r->lvl = MS_NOTFOUND;
                mix_source_state(false, k + 1, MS_NOTFOUND, NULL);
            }
        }

        if (now < next_tick) {
            usleep(5000);
            continue;
        }
        next_tick = now + 1000 / MV_FPS;

        /* The newest pictures into the views: the large ones at every tick, the small ones at thumb_fps (half a
         * tick early, so 15 is every other tick). */
        bool tiles_due = now >= next_tiles;
        if (tiles_due)
            next_tiles = now + 1000 / mix_thumb_fps() - 1000 / MV_FPS / 2;
        for (int k = 0; k < MIX_SRC; k++) {
            struct mv_rx *r = &rx[k];
            if (!r->held)
                continue;
            if (tiles_due && r->new_tile) {
                r->new_tile = false;
                if (mv_take(&vw[2 + k], &r->last) && r->lvl != MS_LIVE) {
                    r->lvl = MS_LIVE;
                    mix_source_state(false, k + 1, MS_LIVE, NULL);
                }
            }
        }
        for (int b = 0; b < 2; b++) {
            unsigned seq = __atomic_load_n(&mix.big_seq[b], __ATOMIC_ACQUIRE);
            if (seq == big_seq[b])
                continue;
            pthread_mutex_lock(&mix.big_lock);
            big_seq[b] = mix.big_seq[b];
            memcpy(vw[b].px, mix.big[b], (size_t)MIX_BIG_W * MIX_BIG_H * 2);
            pthread_mutex_unlock(&mix.big_lock);
            vw[b].has = vw[b].dirty = true;
        }

        /* Onto the canvas: the views whose picture or labels changed. */
        bool changed = false;
        pthread_mutex_lock(&mix.lock);
        bool vis[MIX_SRC];
        memcpy(vis, mix.visible, sizeof vis);
        pthread_mutex_unlock(&mix.lock);
        for (int i = 0; i < MV_VIEWS; i++) {
            struct mv_view *v = &vw[i];
            int k = v->k;
            struct mv_rx *r = k ? &rx[k - 1] : NULL;
            bool live = r && r->recv && r->got && now - r->frame <= 3000;
            const char *note = !k ? "" : !mix.src[k - 1].set ? "" : live ? "" :
                               r->recv && r->got ? "no video" : r->recv ? "connecting" :
                               vis[k - 1] ? "on the network" : "not found";
            if (i >= 2 && !live && v->has && k && mix.src[k - 1].set) { /* its last picture would look live: grey */
                uyvy_fill(v->px, v->w * 2, 0, 0, v->w, v->h, MV_Y_EMPTY, 128, 128);
                v->has = false;
                v->dirty = true;
            }
            char label[200], num[16] = "";
            int tally = i == 0 ? MIX_PREVIEW : i == 1 ? MIX_PROGRAM :
                        (k == prog && !blank) || (k && on_ovl[k - 1]) ? MIX_PROGRAM : k == prev ? MIX_PREVIEW : 0;
            const uint8_t *border = tally == MIX_PROGRAM ? mv_red : tally == MIX_PREVIEW ? mv_green : mv_grey;
            if (k)
                snprintf(num, sizeof num, "%d", k);
            const char *name = k && mix.src[k - 1].set ? mix_label(k) : "";
            if (i < 2)
                snprintf(label, sizeof label, "%s   %s  %s%s", i ? "PROGRAM" : "PREVIEW", num, name,
                         i && blank ? "   BLANK" : i && frozen ? (ovl ? "   FROZEN  +  OVERLAY" : "   FROZEN")
                                                          : ovl ? "   +  OVERLAY" : "");
            else
                snprintf(label, sizeof label, "%s  %s%s", num, name, k && on_ovl[k - 1] ? "   (overlay)" : "");
            char sig[sizeof v->sig];
            snprintf(sig, sizeof sig, "%s|%s|%d", label, note, tally);
            if (!v->dirty && !strcmp(sig, v->sig))
                continue;
            snprintf(v->sig, sizeof v->sig, "%s", sig);
            v->dirty = false;
            mv_compose(cv, v, face_mv, i < 2, label, i == 1 && blank ? "BLANK" : note, border);
            changed = true;
        }
        if (changed || now - last_post >= 1000) {
            NDIlib_video_frame_v2_t f = { .xres = MV_W, .yres = MV_H, .FourCC = NDIlib_FourCC_video_type_UYVY,
                                          .frame_rate_N = MV_FPS, .frame_rate_D = 1,
                                          .picture_aspect_ratio = 16.0f / 9.0f,
                                          .frame_format_type = NDIlib_frame_format_type_progressive,
                                          .timecode = 0, .p_data = cv, .line_stride_in_bytes = MV_W * 2,
                                          .timestamp = INT64_MAX };
            uint64_t us = clock_us(CLOCK_MONOTONIC);
            for (int i = 0; i < nm; i++)
                post_frame(M[i], &f, us);
            if (ndi_out_wants(NM, now))
                ndi_out_put(NM, cv, MV_FPS, 1, now);
            last_post = now;
        }
    }
    for (int k = 0; k < MIX_SRC; k++)
        if (rx[k].recv)
            mv_rx_close(&rx[k]);
    if (find)
        ndi->find_destroy(find);
    for (int i = 0; i < MV_VIEWS; i++) {
        free(vw[i].px);
        free(vw[i].label.a);
        free(vw[i].note.a);
    }
    if (face_mv)
        FT_Done_Face(face_mv);
    if (lib)
        FT_Done_FreeType(lib);
    free(cv);
    return NULL;
}
