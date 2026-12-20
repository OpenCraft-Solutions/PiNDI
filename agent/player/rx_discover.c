/* The receiver without a stream yet: no monitor, live switches, and keeping a finder. */
#include "rx.h"
#include "device.h"
#include "frame.h"
#include "output.h"
#include "source_switch.h"
#include "status.h"

/* No monitor on this output: don't receive anything. */
void rx_no_monitor(struct output *o, struct rx *r, uint64_t now)
{
    if (r->recv) {
        LOG("ndi: output %d: monitor gone, disconnecting %s", o->n, r->cur_src);
        ndi->recv_destroy(r->recv);
        r->recv = NULL;
        rx_audio_reset(o, r);
    }
    status_set(o, "no monitor", "", "", "");
    /* Still discover for the web UI's source list, so a stream can be picked before a monitor is
     * plugged in. */
    if (sources_owner(o) && !access("/run/avahi-daemon/socket", F_OK)) {
        if (!r->find)
            rx_make_finder(r, now);
        if (r->find && now - r->last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(r->find, &count);
            sources_publish(srcs, count);
            r->last_sources = now;
        }
    }
    usleep(300000);
}

/* Live switch to another stream: keep the picture until the new one's first frame (max 6 s). */
void rx_live_switch(struct output *o, struct rx *r, uint64_t now)
{
    if (now - r->switch_check < 300)
        return;
    r->switch_check = now;
    int sw = switch_poll(o, &r->switch_seen);
    if (!sw)
        return;
    if (r->recv) {
        rx_disconnect(o, r);
        if (r->got_frame)
            r->splash_at = now + 6000;
        else
            request_splash(o);
    }
    r->on_backup = false;
    r->search_since = now;
    r->failed_src[0] = 0;
    status_set(o, "searching", "", "", "");
    if (sw == 2)
        rx_new_finder(o, r);
}

/* A finder made before the device had an address (at boot, before the link is up) asks the
 * network again only after several seconds: make a new one as soon as there is an address. */
void rx_ip_check(struct output *o, struct rx *r, uint64_t now)
{
    if (!r->find || !r->find_no_ip || now - r->ip_check < 250)
        return;
    char ip[64];
    r->ip_check = now;
    read_ip(ip, sizeof ip);
    if (strcmp(ip, "no network")) {
        LOG("ndi: output %d: network up (%s), restarting discovery", o->n, ip);
        ndi->find_destroy(r->find);
        r->find = NULL;
    }
}

/* Discovery needs avahi; give it up to 20 s to appear after boot. True: no finder yet, start over. */
bool rx_ensure_finder(struct output *o, struct rx *r, uint64_t now)
{
    if (r->find)
        return false;
    if (access("/run/avahi-daemon/socket", F_OK) && now - start_ms < 20000) {
        status_set(o, "waiting for network", "", "", "");
        usleep(100000);
        return true;
    }
    rx_make_finder(r, now);
    r->last_count = UINT32_MAX;
    char ip[64];
    read_ip(ip, sizeof ip);
    r->find_no_ip = !strcmp(ip, "no network");
    if (!r->find) {
        LOG("ndi: output %d: cannot create finder", o->n);
        usleep(1000000);
        return true;
    }
    return false;
}
