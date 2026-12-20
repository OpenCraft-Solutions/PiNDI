/* The mixer's sources: finding them, what is known of each. */
#include "mix_sources.h"
#include "mix_state.h"
#include "output.h"
#include "source_switch.h"
#include "status.h"
#include "swdec.h"

/* A thread's view of source k changed (lvl: MS_*; av: the program/preview thread, else the multiview's). */
void mix_source_state(bool av, int k, int lvl, const char *vid)
{
    pthread_mutex_lock(&mix.lock);
    int *p = av ? &mix.lvl_av[k - 1] : &mix.lvl_mv[k - 1];
    bool changed = *p != lvl || (vid && strcmp(vid, mix.vid[k - 1]));
    *p = lvl;
    if (vid)
        snprintf(mix.vid[k - 1], sizeof mix.vid[k - 1], "%s", vid);
    pthread_mutex_unlock(&mix.lock);
    if (changed)
        mix_publish();
}

/* Connecting to source k (1-based; 0: the overlay) named src at url: true if this device can't reach that address
 * (url_reachable), said in the log once for each address. */
bool mix_unreachable(int k, const char *src, const char *url)
{
    static char said[MIX_SRC + 1][64];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (url_reachable(url))
        return false;
    char host[64];
    url_host(url, host, sizeof host);
    pthread_mutex_lock(&lock);
    bool news = k >= 0 && k <= MIX_SRC && strcmp(said[k], host);
    if (news)
        snprintf(said[k], sizeof said[k], "%s", host);
    pthread_mutex_unlock(&lock);
    if (news)
        LOG("mixer: %s announces %s, which this device can't reach (a self-assigned address: an adapter on the "
            "sender with no network); fix the sender's network or turn that adapter off", src, host);
    return true;
}

/* The discovered sources: which configured ones are on the network. */

/* A stream among the discovered sources: by its stream name (or the whole "HOST (STREAM)" name), from IP ip if
 * that isn't empty. One at an address this device can reach first (url_reachable). */
const NDIlib_source_t *mix_find_stream(const NDIlib_source_t *srcs, uint32_t count, const char *want,
                                              const char *ip)
{
    int other = -1;
    for (uint32_t i = 0; i < count; i++) {
        if (!srcs[i].p_ndi_name || (strcasecmp(srcs[i].p_ndi_name, want) && !name_matches(srcs[i].p_ndi_name, want, "")))
            continue;
        const NDIlib_source_t *s = source_at_ip(&srcs[i], ip); /* from ip: there, even if announced elsewhere */
        if (!s)
            continue;
        if (url_reachable(s->p_url_address))
            return s;
        if (other < 0)
            other = (int)i;
    }
    return other < 0 ? NULL : source_at_ip(&srcs[other], ip);
}

/* Source k among the discovered sources. */
const NDIlib_source_t *mix_find(const NDIlib_source_t *srcs, uint32_t count, int k)
{
    return mix_find_stream(srcs, count, mix.src[k - 1].stream, mix.src[k - 1].ip);
}

void mix_visible(const NDIlib_source_t *srcs, uint32_t count)
{
    bool vis[MIX_SRC], changed = false;
    for (int k = 1; k <= MIX_SRC; k++)
        vis[k - 1] = mix.src[k - 1].set && mix_find(srcs, count, k);
    pthread_mutex_lock(&mix.lock);
    for (int k = 0; k < MIX_SRC; k++) {
        changed |= mix.visible[k] != vis[k];
        mix.visible[k] = vis[k];
    }
    pthread_mutex_unlock(&mix.lock);
    if (changed)
        mix_publish();
}

/* Discovery for the mixer's threads: PINDI_EXTRA_IPS and every source's IP are asked directly (other subnets). */
NDIlib_find_instance_t mix_find_create(void)
{
    char ips[1024];
    size_t len = (size_t)snprintf(ips, sizeof ips, "%s", cfg("PINDI_EXTRA_IPS", ""));
    for (int k = 0; k < MIX_SRC && len < sizeof ips; k++)
        if (mix.src[k].set && *mix.src[k].ip)
            len += (size_t)snprintf(ips + len, sizeof ips - len, "%s%s", len ? "," : "", mix.src[k].ip);
    NDIlib_find_create_t fc = { .show_local_sources = true, .p_groups = NULL, .p_extra_ips = *ips ? ips : NULL };
    return ndi->find_create_v2(&fc);
}

/* The output whose thread keeps the web UI's list of visible sources (sources_owner) has this role. */
bool mix_sources_owner(int role)
{
    for (int i = 0; i < nout; i++)
        if (sources_owner(&outs[i]))
            return outs[i].mix_role == role;
    return false;
}
