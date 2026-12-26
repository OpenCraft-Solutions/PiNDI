/* An SRT stream's connection: calling the sender, or listening for it to call (srt_session.h). */
#include "srt_session.h"
#include "device.h"
#include "output.h"
#include "rtp.h"
#include "srt_rx.h"
#include "status.h"

void srt_watch_sock(struct srt_play *p, int s)
{
    int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    srt.epoll_add_usock(p->eid, s, &ev);
    p->in_eid++;
}

/* Wait for the sender to call. */
void srt_listen_start(struct srt_play *p, uint64_t now)
{
    struct output *o = p->o;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)p->u.port) };
    p->lsock = srt_socket(&p->u);
    if (p->lsock >= 0 && !srt.bind(p->lsock, (struct sockaddr *)&a, sizeof a) && !srt.listen(p->lsock, 1)) {
        srt_watch_sock(p, p->lsock);
        status_set(o, "searching", "", "", "");
        p->warned = false;
        return;
    }
    char st[96];
    snprintf(st, sizeof st, "cannot receive on port %d", p->u.port);
    if (!p->warned)
        LOG("srt: output %d: %s: %s (trying again)", o->n, st, srt.getlasterror_str());
    p->warned = true;
    status_set(o, st, p->src, "", "");
    if (p->lsock >= 0)
        srt.close(p->lsock);
    p->lsock = -1;
    p->next_try = now + 2000;
}

/* Call the sender (again a second after a failure). */
void srt_call(struct srt_play *p, uint64_t now)
{
    struct output *o = p->o;
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
    char port[8];
    snprintf(port, sizeof port, "%d", p->u.port);
    p->next_try = now + 1000;
    if (getaddrinfo(p->u.host, port, &hints, &ai) || !ai) {
        char ip[64];
        read_ip(ip, sizeof ip);
        status_set(o, strcmp(ip, "no network") ? "cannot find the sender's address" : "waiting for network", p->src,
                   "", "");
    } else if ((p->sock = srt_socket(&p->u)) >= 0 && srt.connect(p->sock, ai->ai_addr, (int)ai->ai_addrlen) >= 0) {
        srt_watch_sock(p, p->sock);
        p->connect_at = now;
        char ip[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &((struct sockaddr_in *)ai->ai_addr)->sin_addr, ip, sizeof ip);
        snprintf(p->x->from, sizeof p->x->from, "%s:%d", ip, p->u.port);
        if (!p->x->got)
            status_set(o, "connecting", p->src, p->x->from, "");
    } else if (p->sock >= 0) {
        srt.close(p->sock);
        p->sock = -1;
    }
    if (ai)
        freeaddrinfo(ai);
}

/* A sender is calling (accept when there is none says so). */
void srt_take_caller(struct srt_play *p)
{
    struct output *o = p->o;
    struct sockaddr_in a;
    int al = sizeof a;
    int c = srt.accept(p->lsock, (struct sockaddr *)&a, &al);
    if (c < 0)
        return;
    char ip[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
    if (!rtp_from_ok(o, &a)) {
        LOG("srt: output %d: refused %s (not the source IP %s)", o->n, ip, o->source_ip);
        srt.close(c);
    } else if (p->sock >= 0) {
        LOG("srt: output %d: refused %s (already receiving from %s)", o->n, ip, p->x->from);
        srt.close(c);
    } else {
        p->sock = c;
        srt_watch_sock(p, p->sock);
        p->connected = true;
        snprintf(p->x->from, sizeof p->x->from, "%s:%d", ip, ntohs(a.sin_port));
        LOG("srt: output %d: %s connected", o->n, p->x->from);
        if (!p->x->got)
            status_set(o, "connecting", p->src, p->x->from, "");
        memset(&p->prev, 0, sizeof p->prev);
    }
}

/* Our call: connected yet, or failed? False: an offer failed (given up, ret -1). */
bool srt_call_state(struct srt_play *p, uint64_t now)
{
    struct output *o = p->o;
    int st = srt.getsockstate(p->sock);
    if (st == SRTS_CONNECTED) {
        p->connected = true;
        p->warned = false;
        memset(&p->prev, 0, sizeof p->prev);
        LOG("srt: output %d: connected to %s", o->n, p->x->from);
        if (p->offer)
            forward_srt(o, p->sock);
    } else if (st > SRTS_CONNECTED || now - p->connect_at > 5000) {
        char why[96];
        snprintf(why, sizeof why, "%s", srt_why(p->sock));
        if (!p->warned)
            LOG("srt: output %d: cannot connect to %s: %s (trying again)", o->n, p->x->from, why);
        p->warned = true;
        srt.close(p->sock);
        p->sock = -1;
        p->in_eid--;
        if (p->offer) {
            p->ret = -1;
            return false;
        }
        char state[160];
        snprintf(state, sizeof state, "cannot connect: %s", why);
        if (!p->x->got)
            status_set(o, state, p->src, p->x->from, "");
    }
    return true;
}
