/* Connecting what is missing (sources are looked for every 250 ms), and keeping the lists fresh. */
#include "mav.h"
#include "device.h"
#include "mix_sources.h"
#include "mix_state.h"
#include "status.h"

/* A receiver for source r->k, if discovery lists it. */
static void mav_connect_source(struct mav *s, int i, const NDIlib_source_t *srcs, uint32_t count, uint64_t now)
{
    struct mix_rx *r = &s->rx[i];
    if (!r->k || r->recv)
        return;
    const NDIlib_source_t *pick = mix_find(srcs, count, r->k);
    if (!pick)
        return;
    s->last_found = now;
    char name[128];
    snprintf(name, sizeof name, "PiNDI %s mixer %s", serial, i ? "B" : "A");
    NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *pick,
                                   .color_format = s->uniform ? mix_color(r->k) : NDIlib_recv_color_format_BGRX_BGRA,
                                   .bandwidth = NDIlib_recv_bandwidth_highest,
                                   .allow_video_fields = false, .p_ndi_recv_name = name };
    snprintf(r->src, sizeof r->src, "%s", pick->p_ndi_name);
    snprintf(r->url, sizeof r->url, "%s", pick->p_url_address ? pick->p_url_address : "");
    r->recv = ndi->recv_create_v3(&rc);
    if (!r->recv) {
        LOG("mixer: cannot create receiver for %s", r->src);
        return;
    }
    LOG("mixer: source %d (%s): connecting to %s (%s)", r->k, mix_label(r->k), r->src, r->url);
    mix_unreachable(r->k, r->src, r->url);
    r->start = now;
    r->alive = now + 5000; /* grace period for the first connection */
    r->got = false;
    r->tally = -1;
    mix_source_state(true, r->k, MS_CONNECTING, NULL);
}

/* The overlay for the NDI outputs, received here while the program display doesn't share its own. */
static void mav_connect_overlay(struct mav *s, const NDIlib_source_t *srcs, uint32_t count, uint64_t now)
{
    const NDIlib_source_t *opick =
        s->orx_need && !s->shared && !s->orx.recv ? mix_find_stream(srcs, count, mix.ovl, mix.ovl_ip) : NULL;
    if (!opick)
        return;
    char name[128];
    snprintf(name, sizeof name, "PiNDI %s mixer overlay", serial);
    NDIlib_recv_create_v3_t rc = { .source_to_connect_to = *opick, .color_format = NDIlib_recv_color_format_BGRX_BGRA,
                                   .bandwidth = NDIlib_recv_bandwidth_highest, .allow_video_fields = false,
                                   .p_ndi_recv_name = name };
    snprintf(s->orx.src, sizeof s->orx.src, "%s", opick->p_ndi_name);
    s->orx.recv = ndi->recv_create_v3(&rc);
    if (s->orx.recv) {
        LOG("mixer: NDI output PROGRAM: overlay: connecting to %s", s->orx.src);
        mix_unreachable(0, s->orx.src, opick->p_url_address);
        s->orx.alive = now + 5000;
        s->orx.got = false;
        s->orx.tally = -1;
    }
}

/* True: discovery was restarted, start over. */
bool mav_connect(struct mav *s, uint64_t now)
{
    struct mix_rx *rx = s->rx;
    bool missing = (rx[s->ip].k && !rx[s->ip].recv) || (s->iv >= 0 && rx[s->iv].k && !rx[s->iv].recv);
    if (!(missing && now - s->last_list >= 250) && now - s->last_sources < 2000)
        return false;
    uint32_t count = 0;
    const NDIlib_source_t *srcs = ndi->find_get_current_sources(s->find, &count);
    s->last_list = now;
    if (now - s->last_sources >= 2000) {
        if (s->publish_sources)
            sources_publish(srcs, count);
        mix_visible(srcs, count);
        s->last_sources = now;
    }
    if (!missing)
        s->last_found = now;
    for (int i = 0; i < 2; i++)
        mav_connect_source(s, i, srcs, count, now);
    mav_connect_overlay(s, srcs, count, now);
    if (missing && now - s->last_found > 30000 && now - s->find_created > 30000) {
        LOG("mixer: sources not found for 30 s, restarting discovery"); /* the network may have changed */
        ndi->find_destroy(s->find);
        s->find = NULL;
        s->last_found = now;
        return true;
    }
    return false;
}
