/* Stream names, live switching between sources, and the primary output. */
#include "source_switch.h"
#include "configure_output.h"
#include "output.h"
#include "status.h"

/* ------------------------------------------------------------------ NDI receiver (one thread per output) */

/* NDI names look like "HOST (STREAM)". Return a pointer into name for STREAM, length in *len. */
const char *stream_part(const char *name, size_t *len)
{
    const char *p = strstr(name, " (");
    size_t n = strlen(name);
    if (!p || n < 2 || name[n - 1] != ')') {
        *len = n;
        return name;
    }
    p += 2;
    *len = (size_t)(name + n - 1 - p);
    return p;
}

bool name_matches(const char *ndi_name, const char *target, const char *alt)
{
    size_t len;
    const char *s = stream_part(ndi_name, &len);
    return (strlen(target) == len && !strncasecmp(s, target, len)) ||
           (alt[0] && strlen(alt) == len && !strncasecmp(s, alt, len));
}

/* "192.168.1.5:5961" -> true if the host part equals ip. */
bool url_has_ip(const char *url, const char *ip)
{
    size_t n = strlen(ip);
    return url && !strncmp(url, ip, n) && (url[n] == ':' || url[n] == 0);
}

uint64_t start_ms;
static int switch_to(struct output *o, const char *stream, const char *ip, const char *backup, const char *by);

/* Live source switching (web UI / API): out<n>.source holds "stream=", "source_ip=", "backup=" lines.
 * Also a switch asked for by the TV remote (HDMI-CEC). Returns 1 if the target changed, 2 if the source IP
 * changed too (discovery must restart). */
int switch_poll(struct output *o, uint64_t *seen)
{
    char path[64], buf[1024], stream[160] = "", ip[64] = "", backup[160] = "";
    struct stat st;
    bool remote = false;
    pthread_mutex_lock(&o->lock);
    if (o->rc_pending) {
        o->rc_pending = false;
        remote = true;
        snprintf(stream, sizeof stream, "%s", o->rc_stream);
        snprintf(ip, sizeof ip, "%s", o->rc_ip);
        snprintf(backup, sizeof backup, "%s", o->rc_backup);
    }
    pthread_mutex_unlock(&o->lock);
    if (remote)
        return switch_to(o, stream, ip, backup, "remote control");
    snprintf(path, sizeof path, CTL_DIR "/out%d.source", o->n);
    if (stat(path, &st))
        return 0;
    uint64_t stamp = (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
    if (stamp == *seen || stamp == o->source_stale)
        return 0;
    *seen = stamp;
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    while (fgets(buf, sizeof buf, f)) {
        buf[strcspn(buf, "\r\n")] = 0;
        if (!strncmp(buf, "stream=", 7))
            snprintf(stream, sizeof stream, "%.159s", buf + 7);
        else if (!strncmp(buf, "source_ip=", 10))
            snprintf(ip, sizeof ip, "%.63s", buf + 10);
        else if (!strncmp(buf, "backup=", 7))
            snprintf(backup, sizeof backup, "%.159s", buf + 7);
    }
    fclose(f);
    pthread_mutex_lock(&o->lock); /* the web UI's choice: also where the remote's Home goes from now on */
    snprintf(o->home_stream, sizeof o->home_stream, "%s", stream);
    snprintf(o->home_ip, sizeof o->home_ip, "%s", ip);
    snprintf(o->home_backup, sizeof o->home_backup, "%s", backup);
    pthread_mutex_unlock(&o->lock);
    return switch_to(o, stream, ip, backup, NULL);
}

/* Receiver thread: look for stream (from ip, with backup) from now on. by: who asked, for the log. */
static int switch_to(struct output *o, const char *stream, const char *ip, const char *backup, const char *by)
{
    char old_target[160], old_ip[64], old_backup[160];
    snprintf(old_target, sizeof old_target, "%s", o->target);
    snprintf(old_ip, sizeof old_ip, "%s", o->source_ip);
    snprintf(old_backup, sizeof old_backup, "%s", o->backup);
    set_target(o, stream, ip, backup);
    if (!strcmp(old_target, o->target) && !strcmp(old_ip, o->source_ip) && !strcmp(old_backup, o->backup))
        return 0;
    char shown[sizeof o->target];
    stream_shown(o->target, shown, sizeof shown);
    LOG("ndi: output %d: switching to %s from %s%s%s%s%s", o->n, shown, *o->source_ip ? o->source_ip : "any host",
        *o->backup ? ", backup " : "", o->backup, by ? " - " : "", by ? by : "");
    return strcmp(old_ip, o->source_ip) ? 2 : 1;
}

/* The output's main stream among the visible sources: first one that has not just failed, then an address
 * other than left_url (the one the stream was just found to have moved away from); else the first listed. */
const NDIlib_source_t *find_primary(struct output *o, const NDIlib_source_t *srcs, uint32_t count,
                                           const char *failed_src, const char *left_url)
{
    const NDIlib_source_t *pick = NULL;
    int best = -1;
    for (uint32_t i = 0; i < count; i++) {
        if (!srcs[i].p_ndi_name || !name_matches(srcs[i].p_ndi_name, o->target, o->alt))
            continue;
        if (*o->source_ip && !url_has_ip(srcs[i].p_url_address, o->source_ip))
            continue;
        int score = (strcmp(srcs[i].p_ndi_name, failed_src) ? 2 : 0) +
                    (!*left_url || !srcs[i].p_url_address || strcmp(srcs[i].p_url_address, left_url) ? 1 : 0);
        if (score > best) {
            best = score;
            pick = &srcs[i];
        }
    }
    return pick;
}
