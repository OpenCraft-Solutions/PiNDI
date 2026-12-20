/* This device's own capture inputs: finding the one an output's stream names (local_play.c shows it). */
#include "local_input.h"
#include "local_feed.h"
#include "output.h"
#include "source_switch.h"

/* Empty, 127.0.0.1 or one of this device's addresses. */
static bool ip_is_local(const char *ip)
{
    if (!*ip || !strcmp(ip, "127.0.0.1"))
        return true;
    struct ifaddrs *ifa, *p;
    bool local = false;
    if (getifaddrs(&ifa))
        return false;
    for (p = ifa; p && !local; p = p->ifa_next) {
        char a[INET_ADDRSTRLEN];
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET &&
            inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, a, sizeof a))
            local = !strcmp(a, ip);
    }
    freeifaddrs(ifa);
    return local;
}

/* The live local feed the output's stream names: its path in path, else false. */
bool local_find(struct output *o, char *path, size_t n)
{
    if (!*o->target || !ip_is_local(o->source_ip))
        return false;
    for (int i = 1; i <= 8; i++) {
        char p[64], full[160];
        struct local_feed hdr;
        snprintf(p, sizeof p, RUN_DIR "/in%d.local", i);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t r = pread(fd, &hdr, offsetof(struct local_feed, audio), 0);
        close(fd);
        if (r != (ssize_t)offsetof(struct local_feed, audio) || hdr.magic != LOCAL_MAGIC || !hdr.writer_ms ||
            now_ms() - hdr.writer_ms > 3000)
            continue;
        hdr.name[sizeof hdr.name - 1] = 0;
        snprintf(full, sizeof full, "LOCAL (%s)", hdr.name);
        if (name_matches(full, o->target, o->alt)) {
            snprintf(path, n, "%s", p);
            return true;
        }
    }
    return false;
}
