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

/* The discovered sources: which configured ones are on the network. */

/* A stream among the discovered sources: by its stream name (or the whole "HOST (STREAM)" name), from IP ip if
 * that isn't empty. */
const NDIlib_source_t *mix_find_stream(const NDIlib_source_t *srcs, uint32_t count, const char *want,
                                              const char *ip)
{
    for (uint32_t i = 0; i < count; i++) {
        if (!srcs[i].p_ndi_name || (strcasecmp(srcs[i].p_ndi_name, want) && !name_matches(srcs[i].p_ndi_name, want, "")))
            continue;
        if (*ip && !url_has_ip(srcs[i].p_url_address, ip))
            continue;
        return &srcs[i];
    }
    return NULL;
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
