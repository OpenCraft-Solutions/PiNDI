/* What RTP, SRT and local streams (rtp_play, srt_play, local_play) check while they play. */
#include "play_watch.h"
#include "audio_out.h"
#include "frame.h"
#include "output.h"
#include "share.h"
#include "source_switch.h"
#include "status.h"

/* Each pass: false to stop, when the display went away or the stream was switched (*ret: switch_poll's
 * result). The web UI's source list is kept fresh meanwhile. */
bool play_watch(struct output *o, struct play_watch *w, uint64_t now, int *ret)
{
    pthread_mutex_lock(&o->lock);
    bool usable = o->usable;
    pthread_mutex_unlock(&o->lock);
    if (!usable)
        return false;
    if (now - w->last_switch >= 300) {
        w->last_switch = now;
        if ((*ret = switch_poll(o, w->switch_seen)))
            return false;
    }
    if (w->find && sources_owner(o) && now - w->last_sources >= 2000) {
        uint32_t count = 0;
        const NDIlib_source_t *srcs = ndi->find_get_current_sources(w->find, &count);
        sources_publish(srcs, count);
        w->last_sources = now;
    }
    return true;
}

/* A stream without audio, or its audio stopped. last_frame can be a millisecond after now (audio_play reads
 * the clock itself), so no now - last_frame here: it would wrap and close the audio after any frame. */
void play_no_audio(struct output *o, bool got, uint64_t start, uint64_t now)
{
    if (got && o->au.last_frame + 3000 < now && now - start > 3000 && o->au.pcm) {
        audio_close(o);
        audio_info(o, "no audio in this stream");
    }
}

/* Where the stream comes from and its picture, for the outputs following this one. */
void play_share(struct output *o, const char *from, const char *vid)
{
    pthread_mutex_lock(&share_mu);
    snprintf(o->share_url, sizeof o->share_url, "%s", from);
    snprintf(o->share_video, sizeof o->share_video, "%s", vid);
    pthread_mutex_unlock(&share_mu);
}

/* No pictures for a while: the splash, here and on the outputs following this one, until they are back. */
void play_lost(struct output *o, bool audio_on)
{
    share_set_lost(o, true);
    request_splash(o);
    audio_close(o);
    if (audio_on)
        audio_info(o, "");
    status_set(o, "searching", "", "", "");
}
