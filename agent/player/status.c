/* Status files: what each output shows, its outputs and sources. */
#include "status.h"
#include "device.h"
#include "output.h"
#include "share.h"

/* ------------------------------------------------------------------ status for the web UI */

/* A stream as shown (status, splash, logs): an SRT address without its passphrase. */
void stream_shown(const char *s, char *buf, size_t n)
{
    const char *q = strchr(s, '?');
    if (strncasecmp(s, "srt://", 6) || !q) {
        snprintf(buf, n, "%s", s);
        return;
    }
    size_t k = (size_t)(q - s) < n ? (size_t)(q - s) : n - 1;
    memcpy(buf, s, k);
    buf[k] = 0;
    bool encrypted = false;
    char sep = '?';
    for (const char *p = q + 1; *p;) {
        const char *amp = strchr(p, '&');
        size_t l = amp ? (size_t)(amp - p) : strlen(p);
        if (l >= 11 && !strncasecmp(p, "passphrase=", 11)) {
            encrypted = true;
        } else if (l && k + l + 2 < n) {
            buf[k++] = sep;
            memcpy(buf + k, p, l);
            buf[k += l] = 0;
            sep = '&';
        }
        p += l + (amp ? 1 : 0);
    }
    if (encrypted && k + 13 < n)
        memcpy(buf + k, " (encrypted)", 13);
}

void status_set(struct output *o, const char *state, const char *source, const char *url, const char *video)
{
    char buf[1024], path[64], target[sizeof o->target];
    if (!strcmp(o->st.state, state) && !strcmp(o->st.source, source) && !strcmp(o->st.url, url) &&
        !strcmp(o->st.video, video) && !strcmp(o->st.target, o->target))
        return;
    snprintf(o->st.target, sizeof o->st.target, "%s", o->target);
    snprintf(o->st.state, sizeof o->st.state, "%s", state);
    snprintf(o->st.source, sizeof o->st.source, "%s", source);
    snprintf(o->st.url, sizeof o->st.url, "%s", url);
    snprintf(o->st.video, sizeof o->st.video, "%s", video);
    stream_shown(o->target, target, sizeof target);
    snprintf(buf, sizeof buf, "state=%s\ntarget=%s\nsource=%s\nurl=%s\nvideo=%s\n",
             o->st.state, target, o->st.source, o->st.url, o->st.video);
    snprintf(path, sizeof path, RUN_DIR "/out%d.status", o->n);
    write_file_atomic(path, buf);

    /* The same, short, on the splash (also shown right after a stream is lost). */
    char msg[sizeof o->splash_msg], from[80] = "";
    if (*o->source_ip)
        snprintf(from, sizeof from, " from %s", o->source_ip);
    if (!strcmp(state, "waiting for network"))
        snprintf(msg, sizeof msg, "Waiting for the network");
    else if (!strcmp(state, "connecting"))
        snprintf(msg, sizeof msg, "Connecting to %s", source);
    else if (!strcmp(state, "connected, no frames"))
        snprintf(msg, sizeof msg, "%s: connected, no video", source);
    else if (!strncmp(state, "cannot display", 14))
        snprintf(msg, sizeof msg, "%s: %s is too big for this device - use the low-bandwidth preview", source,
                 video);
    else if (!strcmp(state, "searching") || !strncmp(state, "playing", 7))
        snprintf(msg, sizeof msg, "Waiting for %s stream %s%s",
                 !strncasecmp(o->target, "rtp://", 6) ? "H.264 RTP" : !strncasecmp(o->target, "srt://", 6) ? "SRT" : "NDI",
                 target, from);
    else if (!strncmp(state, "cannot", 6))
        snprintf(msg, sizeof msg, "%s: %s", target, state);
    else
        msg[0] = 0;
    pthread_mutex_lock(&o->lock);
    snprintf(o->splash_msg, sizeof o->splash_msg, "%s", msg);
    pthread_mutex_unlock(&o->lock);
    wake();
}

void outputs_publish(void)
{
    static char last[1024];
    char buf[1024];
    size_t len = 0;
    buf[0] = 0;
    for (int i = 0; i < nout && len < sizeof buf; i++) {
        struct output *o = &outs[i];
        char mode[48] = "";
        if (o->active)
            snprintf(mode, sizeof mode, "%dx%d@%d", o->W, o->H, o->mode.vrefresh);
        len += snprintf(buf + len, sizeof buf - len, "%d\t%s\t%s\t%s\t%s\n", o->n, o->conn_name,
                        o->disabled ? "disabled" : o->active ? "connected" : o->standby ? "standby" : "disconnected",
                        mode, o->power_off ? "off" : "on");
    }
    if (!strcmp(buf, last))
        return;
    snprintf(last, sizeof last, "%s", buf);
    write_file_atomic(RUN_DIR "/outputs", buf);
}

/* Visible sources, one "name<TAB>url" per line; rewritten only when the list changes. */
static pthread_mutex_t sources_lock = PTHREAD_MUTEX_INITIALIZER;

void sources_publish(const NDIlib_source_t *srcs, uint32_t count)
{
    static char last[16384];
    char buf[16384];
    size_t len = 0;
    buf[0] = 0;
    for (uint32_t i = 0; i < count && len < sizeof buf - 1; i++)
        len += snprintf(buf + len, sizeof buf - len, "%s\t%s\n",
                        srcs[i].p_ndi_name ? srcs[i].p_ndi_name : "",
                        srcs[i].p_url_address ? srcs[i].p_url_address : "");
    if (len >= sizeof buf)
        len = sizeof buf - 1;
    pthread_mutex_lock(&sources_lock);
    if (strcmp(buf, last)) {
        memcpy(last, buf, len + 1);
        write_file_atomic(RUN_DIR "/sources", buf);
    }
    pthread_mutex_unlock(&sources_lock);
}

/* The output that keeps the visible-sources list for the web UI: the lowest-numbered enabled one. */
bool sources_owner(const struct output *o)
{
    for (int i = 0; i < nout; i++)
        if (!outs[i].disabled)
            return &outs[i] == o;
    return false;
}
