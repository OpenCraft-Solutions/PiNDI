/* While receiving: the stream moving to another address, and the main stream coming back. */
#include "rx.h"
#include "audio_out.h"
#include "local_input.h"
#include "output.h"
#include "source_switch.h"
#include "status.h"

/* The sender restarted and our stream now has another address (its inputs can come back on
 * each other's ports): the receiver would reconnect to the old one, i.e. to another stream.
 * Discovery can list a restarted sender at its old and new address for a while, and pictures
 * arriving don't prove which stream they are (the NDI library only echoes the name asked for).
 * So it moves at once, as before, but doesn't go back to the address it just left while the new
 * one delivers pictures, nor in the first 15 s after the move (an HX sender can take 6-7 s to send
 * the new connection its first frame): else it hopped between the two, reconnecting every couple
 * of seconds. A new address with no picture after that may be left again, and so may one that
 * discovery no longer lists for our stream. The history is this stream's only (left_src). */
static const char *sources_moved_to(struct rx *r, uint64_t now, const NDIlib_source_t *srcs, uint32_t count)
{
    if (r->left_at && (now - r->left_at > 120000 || strcmp(r->left_src, r->cur_src)))
        r->left_url[0] = 0;
    bool listed = false;
    for (uint32_t i = 0; i < count && !listed; i++)
        listed = srcs[i].p_ndi_name && !strcmp(srcs[i].p_ndi_name, r->cur_src) && srcs[i].p_url_address &&
                 !strcmp(srcs[i].p_url_address, r->cur_url);
    bool keep = listed && ((r->got_frame && now - r->last_frame <= 5000) || (r->left_at && now - r->left_at < 15000));
    const char *moved = NULL;
    for (uint32_t i = 0; i < count && !moved; i++)
        if (srcs[i].p_ndi_name && !strcmp(srcs[i].p_ndi_name, r->cur_src) && srcs[i].p_url_address && *r->cur_url &&
            strcmp(srcs[i].p_url_address, r->cur_url) && !(keep && !strcmp(srcs[i].p_url_address, r->left_url)))
            moved = srcs[i].p_url_address;
    return moved;
}

/* Keep the visible-sources list fresh for the web UI while playing too. True: disconnected, start over. */
bool rx_watch_sources(struct output *o, struct rx *r, uint64_t now)
{
    if (!r->recv || now - r->last_sources < 2000)
        return false;
    uint32_t count = 0;
    const NDIlib_source_t *srcs = ndi->find_get_current_sources(r->find, &count);
    if (sources_owner(o))
        sources_publish(srcs, count);
    r->last_sources = now;
    const char *moved = sources_moved_to(r, now, srcs, count);
    if (moved) {
        LOG("ndi: output %d: %s moved from %s to %s, reconnecting", o->n, r->cur_src, r->cur_url, moved);
        snprintf(r->left_url, sizeof r->left_url, "%s", r->cur_url);
        snprintf(r->left_src, sizeof r->left_src, "%s", r->cur_src);
        r->left_at = now;
        ndi->recv_destroy(r->recv);
        r->recv = NULL;
        audio_close(o);
        r->splash_at = now + 6000; /* keep the picture until the stream's first frame */
        r->search_since = now;
        return true;
    }
    /* Our stream is one of this device's inputs again (pindi-sender restarted): take it from there. */
    char lpath[64];
    if (!r->on_backup && local_find(o, lpath, sizeof lpath)) {
        LOG("ndi: output %d: %s is this device's own input, showing it directly", o->n, r->cur_src);
        rx_disconnect(o, r);
        return true;
    }
    return false;
}

/* On the backup: switch back as soon as the main stream is there again. The backup's last
 * picture stays up until the main stream's first frame. True: disconnected, start over. */
bool rx_backup_return(struct output *o, struct rx *r, uint64_t now)
{
    if (!r->on_backup || now - r->primary_check < 2000)
        return false;
    r->primary_check = now;
    uint32_t count = 0;
    const NDIlib_source_t *srcs = ndi->find_get_current_sources(r->find, &count);
    if (!find_primary(o, srcs, count, "", ""))
        return false;
    LOG("ndi: output %d: main stream %s is back, leaving the backup", o->n, o->target);
    rx_disconnect(o, r);
    r->on_backup = false;
    r->splash_at = now + 6000;
    return true;
}
