/* The overlay receiver: an output's overlay stream on its own plane. */
#include "overlay_rx.h"
#include "buffer.h"
#include "device.h"
#include "mix_rx.h"
#include "output.h"
#include "share.h"
#include "source_switch.h"

/* ------------------------------------------------------------------ overlay receiver
 *
 * PINDI_OUT<n>_OVERLAY: an NDI stream with an alpha channel (graphics from CasparCG, vMix, OBS, ...), shown over
 * the output's video on a plane of its own. Its own receiver, video only: the sound comes from the main stream. */

enum { OVP_DROP, OVP_SHOWN, OVP_NOALPHA };

/* Straight alpha -> premultiplied, for a plane without the Coverage blend mode. 32-bit stores: the buffer is
 * write-combined. */
static void bgra_premultiply(const uint8_t *s, uint32_t *d, int w)
{
    for (int x = 0; x < w; x++, s += 4) {
        uint32_t a = s[3];
        uint32_t b = (s[0] * a + 127) / 255, g = (s[1] * a + 127) / 255, r = (s[2] * a + 127) / 255;
        d[x] = a << 24 | r << 16 | g << 8 | b;
    }
}

/* Overlay receiver: an overlay picture into a free overlay buffer, next on screen. BGRA is ARGB8888 as it is
 * laid out in memory, so it is copied as it is. */
static int ov_post(struct output *o, const NDIlib_video_frame_v2_t *v)
{
    if (v->FourCC != NDIlib_FourCC_video_type_BGRA)
        return OVP_NOALPHA; /* UYVY / BGRX: the sender sends no transparency */
    int w = v->xres, h = v->yres;
    pthread_mutex_lock(&o->lock);
    if (!o->usable || o->ov_broken || w <= 0 || h <= 0) {
        pthread_mutex_unlock(&o->lock);
        return OVP_DROP;
    }
    if (o->ov_pw != w || o->ov_ph != h) { /* the main thread makes a pool of this size, then the next one */
        if (!o->ov_want_realloc || o->ov_ww != w || o->ov_wh != h) {
            o->ov_ww = w;
            o->ov_wh = h;
            o->ov_want_realloc = true;
        }
        pthread_mutex_unlock(&o->lock);
        wake();
        return OVP_DROP;
    }
    int idx = -1;
    for (int b = 0; b < OV_NBUF && idx < 0; b++)
        if (o->ovstate[b] == B_FREE)
            idx = b;
    if (idx < 0 && o->ov_ready >= 0) { /* replace the picture not shown yet */
        idx = o->ov_ready;
        o->ov_ready = -1;
    }
    if (idx < 0) {
        pthread_mutex_unlock(&o->lock);
        return OVP_DROP;
    }
    o->ovstate[idx] = B_WRITING;
    bool premult = o->ov_premult;
    pthread_mutex_unlock(&o->lock);
    struct buf *b = &o->ov[idx];
    for (int y = 0; y < h; y++) {
        const uint8_t *src = v->p_data + (size_t)y * v->line_stride_in_bytes;
        uint8_t *dst = b->map + (size_t)y * b->pitch;
        if (premult)
            bgra_premultiply(src, (uint32_t *)dst, w);
        else
            memcpy(dst, src, (size_t)w * 4);
    }
    pthread_mutex_lock(&o->lock);
    if (o->ovstate[idx] == B_WRITING) {
        if (o->ov_ready >= 0)
            o->ovstate[o->ov_ready] = B_FREE;
        o->ovstate[idx] = B_READY;
        o->ov_ready = idx;
        o->ovaspect[idx] = v->picture_aspect_ratio > 0 ? v->picture_aspect_ratio : (double)w / h;
        o->ov_on = true;
    }
    pthread_mutex_unlock(&o->lock);
    wake();
    return OVP_SHOWN;
}

/* Overlay receiver: no overlay (stream gone, or without alpha): the main thread takes it off the screen. */
static void ov_lost(struct output *o)
{
    pthread_mutex_lock(&o->lock);
    o->ov_on = false;
    if (o->ov_ready >= 0) {
        o->ovstate[o->ov_ready] = B_FREE;
        o->ov_ready = -1;
    }
    pthread_mutex_unlock(&o->lock);
    wake();
}

/* /run/pindi/out<n>.overlay for the web UI, when it changed. */
void ov_status(struct output *o, const char *state, const char *src, const char *video)
{
    char buf[sizeof o->ov_st], path[64];
    snprintf(buf, sizeof buf, "state=%s\nsource=%.255s\nvideo=%.63s\n", state, src, video);
    if (!strcmp(buf, o->ov_st))
        return;
    if (strncmp(buf, o->ov_st, strcspn(buf, "\n") + 1))
        LOG("overlay: output %d: %s%s%s", o->n, state, *src ? " - " : "", src);
    snprintf(o->ov_st, sizeof o->ov_st, "%s", buf);
    snprintf(path, sizeof path, RUN_DIR "/out%d.overlay", o->n);
    write_file_atomic(path, buf);
}

struct output *mix_ovl_out; /* the program display whose overlay receiver feeds NDI PROGRAM, if any */

void *ov_thread(void *arg)
{
    struct output *o = arg;
    char extra_ips[512], recv_name[128], cur_src[256] = "", cur_url[128] = "";
    const char *extra = cfg("PINDI_EXTRA_IPS", "");
    snprintf(extra_ips, sizeof extra_ips, "%s%s%s", extra, *o->ov_ip && *extra ? "," : "", o->ov_ip);
    snprintf(recv_name, sizeof recv_name, "PiNDI %s overlay %d", serial, o->n);
    NDIlib_find_instance_t find = NULL;
    NDIlib_recv_instance_t recv = NULL;
    uint64_t find_created = 0, last_match = 0, last_alive = 0, recv_start = 0;
    bool got = false;
    /* The newest picture is held: put on the plane at once, or while the mixer's overlay is off (ov_mute) as
     * it goes on. The mixer's NDI PROGRAM takes it from here too (mix_ovl_put), so the stream is received in
     * full once. */
    NDIlib_video_frame_v2_t held;
    bool holding = false, posted = false, shared = false, was_wanted = false;
    uint64_t last_share = 0;
    int tally = -1; /* the mixer's program: on program while the overlay is on air (-1: not told yet) */
    while (running) {
        uint64_t now = now_ms();
        if (__atomic_load_n(&o->ov_broken, __ATOMIC_RELAXED)) {
            ov_status(o, "off: this display cannot show it", "", "");
            if (recv) {
                if (holding)
                    ndi->recv_free_video_v2(recv, &held);
                holding = false;
                ndi->recv_destroy(recv);
                recv = NULL;
            }
            usleep(500000);
            continue;
        }
        if (!find) {
            if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
                ov_status(o, "waiting for network", "", "");
                usleep(100000);
                continue;
            }
            NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL,
                                        .p_extra_ips = *extra_ips ? extra_ips : NULL };
            find = ndi->find_create_v2(&fc);
            find_created = last_match = now;
            if (!find) {
                LOG("overlay: output %d: cannot create finder", o->n);
                usleep(1000000);
                continue;
            }
        }
        if (!recv) {
            ov_status(o, "searching", "", "");
            ndi->find_wait_for_sources(find, 500);
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            int pi = -1; /* one at an address this device can reach first; from ov_ip: there (source_at_ip) */
            for (uint32_t i = 0; i < count; i++) {
                const NDIlib_source_t *s = srcs[i].p_ndi_name && name_matches(srcs[i].p_ndi_name, o->ov_target, "")
                                               ? source_at_ip(&srcs[i], o->ov_ip) : NULL;
                if (s && (pi < 0 || url_reachable(s->p_url_address)))
                    pi = (int)i;
                if (s && url_reachable(s->p_url_address))
                    break;
            }
            const NDIlib_source_t *pick = pi < 0 ? NULL : source_at_ip(&srcs[pi], o->ov_ip);
            if (pick) {
                NDIlib_recv_create_v3_t rc = {
                    .source_to_connect_to = *pick,
                    .color_format = NDIlib_recv_color_format_UYVY_BGRA, /* BGRA whenever there is alpha */
                    .bandwidth = NDIlib_recv_bandwidth_highest,
                    .allow_video_fields = false,
                    .p_ndi_recv_name = recv_name,
                };
                snprintf(cur_src, sizeof cur_src, "%s", pick->p_ndi_name);
                snprintf(cur_url, sizeof cur_url, "%s", pick->p_url_address ? pick->p_url_address : "");
                recv = ndi->recv_create_v3(&rc);
                if (recv) {
                    tally = -1;
                    LOG("overlay: output %d: connecting to %s (%s)", o->n, cur_src, cur_url);
                    ov_status(o, "connecting", cur_src, "");
                    recv_start = now;
                    last_alive = now + 5000; /* grace period for the first connection */
                    got = false;
                }
                last_match = now;
            } else if (now - last_match > 30000 && now - find_created > 30000) {
                ndi->find_destroy(find); /* nothing for a while: in case the network changed */
                find = NULL;
            }
            continue;
        }
        NDIlib_video_frame_v2_t v;
        bool pending = holding && !posted && !__atomic_load_n(&o->ov_mute, __ATOMIC_RELAXED);
        NDIlib_frame_type_e t = ndi->recv_capture_v3(recv, &v, NULL, NULL, pending || o == mix_ovl_out ? 30 : 200);
        now = now_ms();
        bool mute = __atomic_load_n(&o->ov_mute, __ATOMIC_RELAXED);
        bool wanted = mix_ovl_wanted(o);
        if (wanted && !was_wanted) /* NDI PROGRAM wants it again: the picture held, at once */
            shared = false;
        was_wanted = wanted;
        if (t == NDIlib_frame_type_video) {
            if (!got)
                LOG("overlay: output %d: first picture after %llu ms (%dx%d)", o->n,
                    (unsigned long long)(now - recv_start), v.xres, v.yres);
            got = true;
            char vid[64];
            snprintf(vid, sizeof vid, "%dx%d %.2f fps", v.xres, v.yres,
                     v.frame_rate_D ? (double)v.frame_rate_N / v.frame_rate_D : 0.0);
            /* The same picture again (graphics senders send a still one 30 or 60 times a second): nothing to do. */
            bool same = holding && v.FourCC == held.FourCC && v.xres == held.xres && v.yres == held.yres &&
                        v.line_stride_in_bytes == held.line_stride_in_bytes &&
                        !memcmp(v.p_data, held.p_data, (size_t)v.line_stride_in_bytes * (size_t)v.yres);
            if (!same && holding) {
                ndi->recv_free_video_v2(recv, &held);
                holding = false;
            }
            if (same) {
                ndi->recv_free_video_v2(recv, &v);
                ov_status(o, "receiving", cur_src, vid);
            } else if (v.FourCC != NDIlib_FourCC_video_type_BGRA) { /* UYVY / BGRX: the sender sends no transparency */
                ndi->recv_free_video_v2(recv, &v);
                ov_lost(o);
                if (o == mix_ovl_out)
                    mix_ovl_put(NULL);
                ov_status(o, "not shown: no transparency (alpha) in this stream", cur_src, vid);
            } else {
                held = v;
                holding = true;
                posted = shared = false;
                ov_status(o, "receiving", cur_src, vid);
            }
        }
        if (o->mix_role == MIX_PROGRAM && tally != !mute) {
            NDIlib_tally_t tl = { .on_program = !mute, .on_preview = false };
            ndi->recv_set_tally(recv, &tl);
            tally = !mute;
        }
        if (holding && posted && !mute) { /* taken off the plane (the overlay was off, a splash, new buffers) */
            pthread_mutex_lock(&o->lock);
            bool none = o->ov_ready < 0 && o->ov_queued < 0 && o->ov_scanout < 0;
            pthread_mutex_unlock(&o->lock);
            if (none) /* up again: a sender of still graphics may send nothing new */
                posted = false;
        }
        if (holding && !posted && !mute) /* again later if the plane wasn't ready */
            posted = ov_post(o, &held) != OVP_DROP;
        if (holding && wanted && !shared && now - last_share >= (uint64_t)mix_ovl_ms()) { /* NDI PROGRAM: 30 a second at most */
            mix_ovl_put(&held);
            shared = true;
            last_share = now;
        }
        if (ndi->recv_get_no_connections(recv) > 0 && now > last_alive)
            last_alive = now;
        if (t == NDIlib_frame_type_error || (now > last_alive && now - last_alive > 3000)) {
            LOG("overlay: output %d: lost %s", o->n, cur_src);
            if (holding)
                ndi->recv_free_video_v2(recv, &held);
            holding = false;
            ndi->recv_destroy(recv);
            recv = NULL;
            ov_lost(o);
            if (o == mix_ovl_out)
                mix_ovl_put(NULL);
        }
    }
    if (recv) {
        if (holding)
            ndi->recv_free_video_v2(recv, &held);
        ndi->recv_destroy(recv);
    }
    if (find)
        ndi->find_destroy(find);
    ov_lost(o);
    return NULL;
}
