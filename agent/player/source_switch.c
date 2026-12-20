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

/* Whether this device can reach the host of NDI URL "ip:port". Not a self-assigned address (169.254.x.x: a sender
 * announcing a network adapter that got no address, e.g. a PC with Wi-Fi and a cable) unless this device has one too.
 * Without a URL, or with any other address: yes. */
bool url_reachable(const char *url)
{
    unsigned a, b;
    if (!url || sscanf(url, "%u.%u.", &a, &b) != 2 || a != 169 || b != 254)
        return true;
    bool own = false;
    struct ifaddrs *ifa, *p;
    if (getifaddrs(&ifa))
        return true;
    for (p = ifa; p && !own; p = p->ifa_next)
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET) {
            uint32_t ip = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
            own = (ip >> 16) == ((169u << 8) | 254u);
        }
    freeifaddrs(ifa);
    return own;
}

/* Source src, wanted from ip ("": any host). Itself if it is announced at ip (or any will do). Announced at an
 * address this device can't reach (url_reachable: a sender's adapter without a network), but asked for at ip: the
 * same stream at ip, on the announced port (a sender takes connections on all its addresses). Else NULL. The
 * copy is the calling thread's own, until its next call. */
const NDIlib_source_t *source_at_ip(const NDIlib_source_t *src, const char *ip)
{
    static __thread NDIlib_source_t at;
    static __thread char url[96];
    if (!*ip || url_has_ip(src->p_url_address, ip))
        return src;
    if (!src->p_url_address || url_reachable(src->p_url_address))
        return NULL;
    const char *port = strrchr(src->p_url_address, ':');
    snprintf(url, sizeof url, "%s%s", ip, port ? port : "");
    at = *src;
    at.p_url_address = url;
    return &at;
}

/* The host part of NDI URL "ip:port" into out (n bytes). */
void url_host(const char *url, char *out, size_t n)
{
    snprintf(out, n, "%s", url ? url : "");
    char *c = strrchr(out, ':');
    if (c && !strchr(c, ']'))
        *c = 0;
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

/* The output's main stream among the visible sources: first one at an address this device can reach, then one
 * that has not just failed, then an address other than left_url (the one the stream was just found to have moved
 * away from); else the first listed. */
const NDIlib_source_t *find_primary(struct output *o, const NDIlib_source_t *srcs, uint32_t count,
                                           const char *failed_src, const char *left_url)
{
    int best = -1, best_i = -1;
    for (uint32_t i = 0; i < count; i++) {
        if (!srcs[i].p_ndi_name || !name_matches(srcs[i].p_ndi_name, o->target, o->alt))
            continue;
        const NDIlib_source_t *s = source_at_ip(&srcs[i], o->source_ip);
        if (!s)
            continue;
        int score = (url_reachable(s->p_url_address) ? 4 : 0) + (strcmp(s->p_ndi_name, failed_src) ? 2 : 0) +
                    (!*left_url || !s->p_url_address || strcmp(s->p_url_address, left_url) ? 1 : 0);
        if (score > best) {
            best = score;
            best_i = (int)i;
        }
    }
    return best_i < 0 ? NULL : source_at_ip(&srcs[best_i], o->source_ip);
}
