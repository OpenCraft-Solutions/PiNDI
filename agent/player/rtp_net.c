/* RTP: URLs, sockets and headers. */
#include "rtp_net.h"

/* "rtp://239.1.2.3:5004", "rtp://:5004" or "rtp://@:5004" (as VLC writes it). *group: the multicast
 * group (network order), 0 for unicast. Ports up to 65532: the next three carry RTCP and audio. */
bool rtp_url(const char *s, uint32_t *group, int *port)
{
    if (strncasecmp(s, "rtp://", 6))
        return false;
    s += 6;
    if (*s == '@')
        s++;
    const char *colon = strrchr(s, ':');
    char host[32], *end;
    if (!colon || (size_t)(colon - s) >= sizeof host)
        return false;
    memcpy(host, s, (size_t)(colon - s));
    host[colon - s] = 0;
    long p = strtol(colon + 1, &end, 10);
    struct in_addr a = { 0 };
    if (*end || p < 1024 || p > 65532 || (*host && inet_pton(AF_INET, host, &a) != 1))
        return false;
    if (*host && (ntohl(a.s_addr) >> 28) != 14)
        a.s_addr = 0; /* a unicast address: it can only be this device's own */
    if (group)
        *group = a.s_addr;
    if (port)
        *port = (int)p;
    return true;
}

/* A UDP socket on port (joined to group if it is one), -1 on failure (errno). */
int rtp_socket(uint32_t group, int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int one = 1, buf = 4 << 20; /* a 1080p keyframe arrives as one burst of 100+ packets */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf); /* up to net.core.rmem_max: Large network buffers */
    /* Bound to the group itself, so another group on the same port isn't received too. */
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = group };
    struct ip_mreq mr = { .imr_multiaddr.s_addr = group, .imr_interface.s_addr = INADDR_ANY };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) ||
        (group && setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr))) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

/* RTP packet header: the payload's offset and length; false if it isn't an RTP packet. */
bool rtp_header(const uint8_t *p, size_t n, size_t *off, size_t *len)
{
    if (n < 12 || (p[0] >> 6) != 2)
        return false;
    size_t h = 12 + (size_t)(p[0] & 15) * 4;
    if (p[0] & 0x10) { /* header extension */
        if (n < h + 4)
            return false;
        h += 4 + ((size_t)p[h + 2] << 8 | p[h + 3]) * 4;
    }
    size_t pad = (p[0] & 0x20) ? p[n - 1] : 0;
    if (h + pad > n)
        return false;
    *off = h;
    *len = n - h - pad;
    return true;
}

uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
