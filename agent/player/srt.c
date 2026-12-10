/* SRT streams: is the sender there (srt_probe)? srt_play.c plays them. */
#include "srt.h"
#include "output.h"
#include "rtp.h"
#include "srt_lib.h"
#include "srt_url.h"

/* Display in standby with an SRT stream: is the sender there? One try (about a second): wakes the
 * display when it is. */
bool srt_probe(struct output *o)
{
    struct srt_url u;
    const char *err;
    if (!srt_parse(o->target, &u, &err) || !srt_load()) {
        usleep(500000);
        return false;
    }
    bool found = false;
    int s = srt_socket(&u), eid = srt.epoll_create(), c = -1;
    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR, rd[2], rn = 2;
    if (s >= 0 && eid >= 0) {
        if (u.listen) {
            struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)u.port) };
            if (!srt.bind(s, (struct sockaddr *)&a, sizeof a) && !srt.listen(s, 1)) {
                srt.epoll_add_usock(eid, s, &ev);
                struct sockaddr_in from;
                int fl = sizeof from;
                if (srt.epoll_wait(eid, rd, &rn, NULL, NULL, 1000, NULL, NULL, NULL, NULL) > 0 &&
                    (c = srt.accept(s, (struct sockaddr *)&from, &fl)) >= 0)
                    found = rtp_from_ok(o, &from);
            }
        } else {
            struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
            char port[8];
            snprintf(port, sizeof port, "%d", u.port);
            if (!getaddrinfo(u.host, port, &hints, &ai) && ai && srt.connect(s, ai->ai_addr, (int)ai->ai_addrlen) >= 0) {
                for (int i = 0; i < 20 && srt.getsockstate(s) < SRTS_CONNECTED; i++)
                    usleep(50000);
                found = srt.getsockstate(s) == SRTS_CONNECTED;
            }
            if (ai)
                freeaddrinfo(ai);
        }
    }
    if (c >= 0)
        srt.close(c);
    if (s >= 0)
        srt.close(s);
    if (eid >= 0)
        srt.epoll_release(eid);
    if (!found)
        usleep(500000);
    return found;
}
