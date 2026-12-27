/* The multiview's receivers: one low-bandwidth stream per source, connected, read and watched. */
#include "mv_state.h"
#include "device.h"
#include "mix_rx.h"
#include "mix_sources.h"
#include "source_switch.h"
#include "status.h"

/* The NDI output is always drawn; the displays while one has a monitor. */
bool mv_usable(struct mv *s)
{
    bool usable = s->NM->started;
    for (int i = 0; i < s->nm; i++) {
        pthread_mutex_lock(&s->M[i]->lock);
        bool u = s->M[i]->usable;
        pthread_mutex_unlock(&s->M[i]->lock);
        usable |= u;
        status_set(s->M[i], u ? "playing" : "no monitor", u ? "Multiview" : "", "", u ? "1920x1080, 30 fps" : "");
    }
    return usable;
}

static void mv_list(struct mv *s, const NDIlib_source_t *srcs, uint32_t count, uint64_t now)
{
    if (s->publish_sources)
        sources_publish(srcs, count);
    mix_visible(srcs, count);
    s->last_sources = now;
}

/* No monitor: receive nothing (the sources' list is still kept for the web UI). */
void mv_idle(struct mv *s, uint64_t now)
{
    for (int k = 0; k < MIX_SRC; k++)
        if (s->rx[k].recv) {
            mv_rx_close(&s->rx[k]);
            s->rx[k].lvl = MS_NOTFOUND;
            mix_source_state(false, k + 1, MS_NOTFOUND, NULL);
        }
    if (s->publish_sources && !s->find && !access("/run/avahi-daemon/socket", F_OK)) {
        s->find = mix_find_create();
        s->find_created = now;
    }
    if (s->find && now - s->last_sources >= 2000) {
        uint32_t count = 0;
        const NDIlib_source_t *srcs = ndi->find_get_current_sources(s->find, &count);
        mv_list(s, srcs, count, now);
    }
    s->was_usable = false;
    usleep(300000);
}

/* Discovery needs avahi; give it up to 20 s to appear after boot. True: no finder yet, start over. */
bool mv_ensure_finder(struct mv *s, uint64_t now)
{
    if (s->find)
        return false;
    if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
        usleep(100000);
        return true;
    }
    s->find = mix_find_create();
    s->find_created = s->last_list = s->last_found = now;
    if (!s->find) {
        LOG("mixer: multiview: cannot create finder");
        usleep(1000000);
        return true;
    }
    return false;
}

static void mv_connect_source(struct mv *s, int k, const NDIlib_source_t *srcs, uint32_t count, uint64_t now)
{
    struct mv_rx *r = &s->rx[k];
    if (!mix.src[k].set || r->recv)
        return;
    const NDIlib_source_t *pick = mix_find(srcs, count, k + 1);
    if (!pick)
        return;
    s->last_found = now;
    char name[128];
    snprintf(name, sizeof name, "PiNDI %s multiview %d", serial, k + 1);
    NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *pick, .color_format = mix_color(k + 1),
                                   .bandwidth = NDIlib_recv_bandwidth_lowest,
                                   .allow_video_fields = false, .p_ndi_recv_name = name };
    r->recv = ndi->recv_create_v3(&rc);
    if (!r->recv)
        return;
    snprintf(r->src, sizeof r->src, "%s", pick->p_ndi_name);
    LOG("mixer: multiview: source %d (%s): connecting to %s", k + 1, mix_label(k + 1), r->src);
    r->unreach[0] = 0;
    if (mix_unreachable(k + 1, r->src, pick->p_url_address))
        url_host(pick->p_url_address, r->unreach, sizeof r->unreach);
    r->start = now;
    r->alive = now + 5000;
    r->got = false;
    r->tally = -1;
    r->lvl = MS_CONNECTING;
    mix_source_state(false, k + 1, MS_CONNECTING, NULL);
}

/* Connect the sources not connected yet (looked for every 500 ms), keep the web UI's list fresh. True:
 * discovery was restarted, start over. */
bool mv_connect(struct mv *s, uint64_t now)
{
    bool missing = false;
    for (int k = 0; k < MIX_SRC; k++)
        missing |= mix.src[k].set && !s->rx[k].recv;
    if (!(missing && now - s->last_list >= 500) && now - s->last_sources < 2000)
        return false;
    uint32_t count = 0;
    const NDIlib_source_t *srcs = ndi->find_get_current_sources(s->find, &count);
    s->last_list = now;
    if (now - s->last_sources >= 2000)
        mv_list(s, srcs, count, now);
    if (!missing)
        s->last_found = now;
    for (int k = 0; k < MIX_SRC; k++)
        mv_connect_source(s, k, srcs, count, now);
    if (missing && now - s->last_found > 30000 && now - s->find_created > 30000) {
        ndi->find_destroy(s->find); /* nothing for a while: in case the network changed */
        s->find = NULL;
        return true;
    }
    return false;
}
