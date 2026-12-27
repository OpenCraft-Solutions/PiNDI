/* The start of each pass: what the mixer wants, whether anything shows it, and keeping a finder. */
#include "mav.h"
#include "audio_out.h"
#include "mix_sources.h"
#include "mix_state.h"
#include "ndi_out.h"
#include "overlay_rx.h"
#include "source_switch.h"
#include "status.h"

void mav_read(struct mav *s, uint64_t now)
{
    pthread_mutex_lock(&mix.lock);
    s->want_p = mix.program;
    s->want_v = mix.preview;
    s->blank = mix.blank;
    s->fade_req = mix.fade_req;
    s->ovl_on = mix.overlay && !mix.blank;
    s->frozen = mix.freeze;
    mix.fade_req = false;
    pthread_mutex_unlock(&mix.lock);
    if (s->want_v == s->want_p)
        s->want_v = 0;
    /* The overlay is received for PROGRAM and PREVIEW only while something receives one of them (and 10 s
     * after), or a multiview or (composed) their screens show them: it is a full stream to decode, and converting it costs as much again. */
    s->np_live = (s->NP->started && __atomic_load_n(&s->NP->conns, __ATOMIC_RELAXED) > 0) ||
                 (s->NV->started && __atomic_load_n(&s->NV->conns, __ATOMIC_RELAXED) > 0);
    if (s->np_live)
        s->np_seen = now;
    s->orx_need = s->want_orx && (s->mv_on || (mix.composed && s->na) || (s->np_seen && now - s->np_seen < 10000));
    /* From the program display's overlay receiver while it has one (and the display can show it). */
    s->shared = s->want_orx && mix_ovl_out && mix_ovl_out->ov_thr_started &&
                !__atomic_load_n(&mix_ovl_out->ov_broken, __ATOMIC_RELAXED);
    __atomic_store_n(&mix.ovl_want, s->shared && s->orx_need && s->ovl_on, __ATOMIC_RELAXED);
    bool show_ovl = s->ovl_on && s->ohas; /* the overlay over PROGRAM's NDI pictures */
    s->noy = show_ovl ? s->oy : NULL;
    s->noa = show_ovl ? s->oa : NULL;
}

/* NDI outputs and the multiview always receive; the displays while one has a monitor. */
bool mav_usable(struct mav *s)
{
    bool usable = s->nout_on || s->mv_on;
    for (int i = 0; i < s->na; i++) {
        pthread_mutex_lock(&s->A[i]->lock);
        usable |= s->A[i]->usable;
        pthread_mutex_unlock(&s->A[i]->lock);
    }
    return usable;
}

/* No monitor on any of them: receive nothing, still discover for the web UI. */
void mav_idle(struct mav *s, uint64_t now)
{
    for (int i = 0; i < 2; i++)
        if (s->rx[i].recv) {
            LOG("mixer: no monitor on the program and preview outputs, disconnecting %s", s->rx[i].src);
            mix_rx_close(&s->rx[i]);
            mix_source_state(true, s->rx[i].k, MS_NOTFOUND, NULL);
        }
    for (int i = 0; i < s->np; i++)
        audio_close(s->P[i]);
    mix_status(s->A, s->na, &s->rx[0], now);
    if (!s->find && !access("/run/avahi-daemon/socket", F_OK)) {
        s->find = mix_find_create();
        s->find_created = now;
    }
    if (s->find && now - s->last_sources >= 2000) {
        uint32_t count = 0;
        const NDIlib_source_t *srcs = ndi->find_get_current_sources(s->find, &count);
        if (s->publish_sources)
            sources_publish(srcs, count);
        mix_visible(srcs, count);
        s->last_sources = now;
    }
    usleep(300000);
}

/* Discovery needs avahi; give it up to 20 s to appear after boot. True: no finder yet, start over. */
bool mav_ensure_finder(struct mav *s, uint64_t now)
{
    if (s->find)
        return false;
    if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
        for (int i = 0; i < s->na; i++)
            status_set(s->A[i], "waiting for network", "", "", "");
        usleep(100000);
        return true;
    }
    s->find = mix_find_create();
    s->find_created = s->last_list = now;
    if (!s->find) {
        LOG("mixer: cannot create finder");
        usleep(1000000);
        return true;
    }
    return false;
}
