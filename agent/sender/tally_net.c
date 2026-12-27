/* Tally from a switcher over the network, whatever the video is sent as: TSL UMD V3.1, V4.0 and V5.0 (tsl.c).
 *
 * PINDI_TALLY_PORT     the port listened on, UDP and TCP both (empty: off; the protocol has no port of its own)
 * PINDI_TALLY_FROM     only this address may send (empty: any)
 * PINDI_TALLY_PROGRAM  V3.1: the tally that means program, 2 (default) or 1
 * PINDI_IN<n>_TALLY    the input's display address in the switcher's setup
 *
 * A tally stays until the switcher changes it: many send changes only, and some connect anew for each. */
#include "tally_net.h"
#include "input.h"
#include "tally.h"
#include "tsl.h"

#include <netinet/tcp.h>

#define CONNS 16

static struct {
    struct input *ins;
    int nin, udp, tcp;
    struct in_addr from; /* 0: any */
    struct tsl dgram;
    struct { int fd; uint64_t used; struct tsl t; } conn[CONNS];
    pthread_t thr;
    bool on;
} net;

static void net_tally(void *ctx, int address, int tally)
{
    (void)ctx;
    for (int i = 0; i < net.nin; i++)
        if (net.ins[i].tally_address >= 0 && (address == net.ins[i].tally_address || address == TSL_ALL))
            tally_set(&net.ins[i], TALLY_FROM_NET, tally);
}

static int net_socket(int type, int port)
{
    int fd = socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), one = 1;
    if (fd < 0)
        return -1;
    if (type == SOCK_STREAM) /* (not for UDP: two could have the port then) */
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || (type == SOCK_STREAM && listen(fd, CONNS))) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static bool net_allowed(const struct sockaddr_in *a)
{
    return !net.from.s_addr || a->sin_addr.s_addr == net.from.s_addr;
}

static void net_datagrams(void)
{
    uint8_t p[TSL_MAX * 2 + 4]; /* (every byte could be a doubled DLE) */
    struct sockaddr_in a;
    for (int i = 0; i < 64; i++) {
        socklen_t al = sizeof a;
        ssize_t n = recvfrom(net.udp, p, sizeof p, 0, (struct sockaddr *)&a, &al);
        if (n < 0)
            break;
        if (net_allowed(&a))
            tsl_datagram(&net.dgram, p, (size_t)n);
    }
}

static void net_close(int i)
{
    close(net.conn[i].fd);
    net.conn[i].fd = -1;
}

/* A new connection: in a free place, else in that of the one silent for longest. */
static void net_accept(void)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    int fd = accept4(net.tcp, (struct sockaddr *)&a, &al, SOCK_NONBLOCK | SOCK_CLOEXEC), one = 1, idle = 30, k = 0;
    if (fd < 0)
        return;
    if (!net_allowed(&a)) {
        close(fd);
        return;
    }
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    for (int i = 0; i < CONNS; i++) {
        if (net.conn[i].fd < 0) {
            k = i;
            break;
        }
        if (net.conn[i].used < net.conn[k].used)
            k = i;
    }
    if (net.conn[k].fd >= 0)
        net_close(k);
    net.conn[k].fd = fd;
    net.conn[k].used = now_ms();
    net.conn[k].t = (struct tsl){ .fn = net_tally, .v31_program = net.dgram.v31_program };
}

static void net_read(int i)
{
    uint8_t p[4096];
    ssize_t n = recv(net.conn[i].fd, p, sizeof p, 0);
    if (n > 0) {
        net.conn[i].used = now_ms();
        tsl_stream(&net.conn[i].t, p, (size_t)n);
    } else if (!n || (errno != EAGAIN && errno != EINTR)) {
        net_close(i);
    }
}

static void *net_thread(void *arg)
{
    (void)arg;
    while (running) {
        struct pollfd pf[CONNS + 2] = { { .fd = net.udp, .events = POLLIN }, { .fd = net.tcp, .events = POLLIN } };
        for (int i = 0; i < CONNS; i++)
            pf[i + 2] = (struct pollfd){ .fd = net.conn[i].fd, .events = POLLIN };
        if (poll(pf, CONNS + 2, 250) <= 0)
            continue;
        if (pf[0].revents)
            net_datagrams();
        for (int i = 0; i < CONNS; i++)
            if (pf[i + 2].revents)
                net_read(i);
        if (pf[1].revents) /* the last: it may take the place of one polled above */
            net_accept();
    }
    return NULL;
}

static const char *net_setting(const char *key)
{
    const char *v = getenv(key);
    return v ? v : "";
}

/* False: not set up, or it couldn't (every input with an address says so in its status). */
bool tally_net_start(struct input *ins, int nin)
{
    int port = atoi(net_setting("PINDI_TALLY_PORT")), wanted = 0;
    for (int i = 0; i < nin; i++)
        wanted += ins[i].tally_address >= 0;
    if (port < 1 || port > 65535 || !wanted)
        return false;
    net.ins = ins;
    net.nin = nin;
    net.dgram = (struct tsl){ .fn = net_tally, .v31_program = atoi(net_setting("PINDI_TALLY_PROGRAM")) == 1 ? 1 : 2 };
    for (int i = 0; i < CONNS; i++)
        net.conn[i].fd = -1;
    net.from.s_addr = 0;
    const char *from = net_setting("PINDI_TALLY_FROM"), *why = NULL;
    if (*from && inet_pton(AF_INET, from, &net.from) != 1)
        why = "the switcher's address is not an IPv4 address";
    net.udp = why ? -1 : net_socket(SOCK_DGRAM, port);
    net.tcp = net.udp < 0 ? -1 : net_socket(SOCK_STREAM, port);
    if (!why && net.tcp < 0)
        why = errno == EADDRINUSE ? "something else uses its port" : strerror(errno);
    net.on = !why && !pthread_create(&net.thr, NULL, net_thread, NULL);
    if (net.on) {
        LOG("tally: TSL UMD on port %d (UDP and TCP)%s%s", port, *from ? ", only from " : "", from);
        return true;
    }
    if (net.udp >= 0)
        close(net.udp);
    if (net.tcp >= 0)
        close(net.tcp);
    char msg[96];
    snprintf(msg, sizeof msg, "from the switcher (TSL): %s", why ? why : "no thread for it");
    for (int i = 0; i < nin; i++)
        if (ins[i].tally_address >= 0)
            tally_problem(&ins[i], msg);
    return false;
}

void tally_net_stop(void)
{
    if (!net.on)
        return;
    pthread_join(net.thr, NULL);
    for (int i = 0; i < CONNS; i++)
        if (net.conn[i].fd >= 0)
            net_close(i);
    close(net.udp);
    close(net.tcp);
    net.on = false;
}
