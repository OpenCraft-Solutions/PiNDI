/* Display in standby: keep looking for our stream, and wake the display when it is there. */
#include "rx.h"
#include "output.h"
#include "rtp.h"
#include "rtp_net.h"
#include "source_switch.h"
#include "srt.h"
#include "status.h"

/* A switch while the display sleeps: what is looked for from now on is the new stream. */
void rx_standby_switch(struct output *o, struct rx *r, uint64_t now)
{
    if (now - r->switch_check < 300)
        return;
    r->switch_check = now;
    int sw = switch_poll(o, &r->switch_seen);
    if (sw && r->rtp_probe >= 0) {
        close(r->rtp_probe);
        r->rtp_probe = -1;
    }
    if (sw == 2)
        rx_new_finder(o, r);
}

/* An SRT stream: wake as soon as its sender is there. */
static void standby_srt(struct output *o)
{
    status_set(o, "standby (display off)", "", "", "");
    if (srt_probe(o)) {
        rx_wake(o);
        usleep(500000);
    }
}

/* An RTP stream: wake as soon as its packets arrive. */
static void standby_rtp(struct output *o, struct rx *r, uint32_t rtp_group, int rtp_port)
{
    if (r->rtp_probe < 0)
        r->rtp_probe = rtp_socket(rtp_group, rtp_port);
    status_set(o, "standby (display off)", "", "", "");
    struct pollfd pf = { .fd = r->rtp_probe, .events = POLLIN };
    bool found = false;
    if (r->rtp_probe >= 0 && poll(&pf, 1, 500) > 0) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        uint8_t b[2048];
        while (recvfrom(r->rtp_probe, b, sizeof b, 0, (struct sockaddr *)&from, &fl) >= 0)
            found |= rtp_from_ok(o, &from);
    } else if (r->rtp_probe < 0) {
        usleep(500000);
    }
    if (found) {
        rx_wake(o);
        usleep(500000);
    }
}

/* An NDI stream: wake when discovery lists it, or its backup. */
static void standby_ndi(struct output *o, struct rx *r, uint64_t now)
{
    if (!r->find) { /* discovery may have been restarted just before the display went off */
        rx_make_finder(r, now);
        if (!r->find) {
            usleep(1000000);
            return;
        }
    }
    if (r->recv)
        rx_disconnect(o, r);
    status_set(o, "standby (display off)", "", "", "");
    uint32_t count = 0;
    const NDIlib_source_t *srcs = ndi->find_get_current_sources(r->find, &count);
    if (sources_owner(o))
        sources_publish(srcs, count);
    bool found = find_primary(o, srcs, count, "", "") != NULL;
    for (uint32_t i = 0; i < count && !found && *o->backup; i++)
        found = srcs[i].p_ndi_name && name_matches(srcs[i].p_ndi_name, o->backup, "");
    if (found)
        rx_wake(o);
    usleep(500000);
}

void rx_standby(struct output *o, struct rx *r, uint64_t now, bool rtp, bool srt_, uint32_t rtp_group, int rtp_port)
{
    if (srt_)
        standby_srt(o);
    else if (rtp)
        standby_rtp(o, r, rtp_group, rtp_port);
    else
        standby_ndi(o, r, now);
}
