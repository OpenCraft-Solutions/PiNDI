/* H.264 over RTP: destinations and sockets. */
#include "rtp_out.h"

#define RTP_TTL 16             /* multicast hops (ffmpeg's default) */

/* Wall clock, 100 ns since 1970 (as NDI timestamps and capture_time()). */
int64_t now_100ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 10000000 + ts.tv_nsec / 100;
}

static bool rtp_parse_dest(const char *s, struct sockaddr_in *a)
{
    char ip[32];
    const char *colon = strrchr(s, ':');
    char *end;
    if (!colon || colon - s >= (long)sizeof ip)
        return false;
    memcpy(ip, s, (size_t)(colon - s));
    ip[colon - s] = 0;
    long port = strtol(colon + 1, &end, 10);
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)port);
    return !*end && port >= 1024 && port <= 65532 && inet_pton(AF_INET, ip, &a->sin_addr) == 1;
}

bool rtp_open(struct rtp_out *r, int n, const char *dest, const char *name, bool audio, double fps)
{
    memset(r, 0, sizeof *r);
    r->fd = -1;
    snprintf(r->dest, sizeof r->dest, "%s", dest);
    snprintf(r->name, sizeof r->name, "%s", name);
    snprintf(r->sdp_path, sizeof r->sdp_path, RUN_DIR "/in%d.sdp", n);
    r->audio = audio;
    r->fps = fps;
    if (!rtp_parse_dest(dest, &r->dst)) {
        LOG("input %d: H.264 RTP: \"%s\" is not an IPv4 address and port (1024-65532)", n, dest);
        return false;
    }
    r->multicast = (ntohl(r->dst.sin_addr.s_addr) >> 28) == 14; /* 224.0.0.0/4 */
    r->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (r->fd < 0)
        return false;
    int ttl = RTP_TTL, tos = 0x88, sndbuf = 1 << 20; /* DSCP AF41: interactive video */
    if (r->multicast)
        setsockopt(r->fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    setsockopt(r->fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
    setsockopt(r->fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    uint32_t rnd[6];
    if (getrandom(rnd, sizeof rnd, 0) != (ssize_t)sizeof rnd)
        for (int i = 0; i < 6; i++)
            rnd[i] = (uint32_t)now_us() * 2654435761u + (uint32_t)i * 40503u;
    r->v.ssrc = rnd[0];
    r->a.ssrc = rnd[1] == rnd[0] ? rnd[1] + 1 : rnd[1];
    r->v.ts_base = rnd[2];
    r->a.ts_base = rnd[3];
    r->v.seq = (uint16_t)rnd[4];
    r->a.seq = (uint16_t)rnd[5];
    unlink(r->sdp_path); /* written with the first keyframe's parameter sets */
    LOG("input %d: H.264 RTP to %s%s, audio to port %d", n, dest, r->multicast ? " (multicast)" : "",
        ntohs(r->dst.sin_port) + 2);
    return true;
}

void rtp_close(struct rtp_out *r)
{
    if (r->fd >= 0)
        close(r->fd);
    r->fd = -1;
}

/* Datagram to the destination's port + port_add. */
void rtp_sendv(struct rtp_out *r, int port_add, struct iovec *iov, int niov)
{
    struct sockaddr_in to = r->dst;
    to.sin_port = htons((uint16_t)(ntohs(r->dst.sin_port) + port_add));
    struct msghdr m = { .msg_name = &to, .msg_namelen = sizeof to, .msg_iov = iov, .msg_iovlen = (size_t)niov };
    sendmsg(r->fd, &m, MSG_NOSIGNAL); /* UDP: a lost packet is the receiver's to cope with */
}

void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
