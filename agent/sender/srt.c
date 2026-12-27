/* SRT outputs: listening or calling, the connection thread, status. */
#include "srt.h"
#include "srt_lib.h"
#include "srt_peer.h"
#include "srt_url.h"

/* SRT options both ends must agree on; set before connecting (inherited by a listener's receivers). */
static bool srt_options(struct srt_out *s, int sock)
{
    int tos = 0x88; /* DSCP AF41, as for RTP */
    srt.setsockflag(sock, SRTO_IPTOS, &tos, sizeof tos);
    if (s->u.latency >= 0 && srt.setsockflag(sock, SRTO_LATENCY, &s->u.latency, sizeof s->u.latency) < 0)
        return false;
    if (*s->u.passphrase &&
        srt.setsockflag(sock, SRTO_PASSPHRASE, s->u.passphrase, (int)strlen(s->u.passphrase)) < 0)
        return false;
    if (*s->u.streamid && !s->u.listen &&
        srt.setsockflag(sock, SRTO_STREAMID, s->u.streamid, (int)strlen(s->u.streamid)) < 0)
        return false;
    return true;
}

static void srt_set_state(struct srt_out *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void srt_set_state(struct srt_out *s, const char *fmt, ...)
{
    char buf[sizeof s->state];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&s->mu);
    if (strcmp(buf, s->state)) {
        if (*buf)
            LOG("input %d: SRT: %s", s->n, buf);
        snprintf(s->state, sizeof s->state, "%s", buf);
    }
    pthread_mutex_unlock(&s->mu);
}

static void srt_add_peer(struct srt_out *s, int sock, const struct sockaddr_in *a)
{
    bool no = false;
    srt.setsockflag(sock, SRTO_SNDSYN, &no, sizeof no);
    srt.setsockflag(sock, SRTO_RCVSYN, &no, sizeof no); /* (cec_out.c reads it) */
    pthread_mutex_lock(&s->mu);
    if (s->npeers == SRT_MAX_PEERS) {
        pthread_mutex_unlock(&s->mu);
        LOG("input %d: SRT: refused a receiver: already %d", s->n, SRT_MAX_PEERS);
        srt.close(sock);
        return;
    }
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof ip);
    snprintf(s->peer_s[s->npeers], sizeof s->peer_s[0], "%s:%d", ip, ntohs(a->sin_port));
    s->peer[s->npeers++] = sock;
    s->joined = true;
    LOG("input %d: SRT: receiver %s connected (%d now)", s->n, s->peer_s[s->npeers - 1], s->npeers);
    pthread_mutex_unlock(&s->mu);
}

/* Connections: a listener accepts receivers; a caller calls its receiver, again when it drops. Receivers
 * whose connection broke are let go here too (a send to them may not fail at once). */
static void *srt_thread(void *arg)
{
    struct srt_out *s = arg;
    int eid = -1;
    uint64_t next_try = 0;
    while (!s->quit) {
        uint64_t now = now_ms();
        if (s->u.listen && s->lsock < 0 && now >= next_try) {
            int l = srt.create_socket();
            struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)s->u.port) };
            if (l >= 0 && srt_options(s, l) && !srt.bind(l, (struct sockaddr *)&a, sizeof a) &&
                !srt.listen(l, SRT_MAX_PEERS)) {
                s->lsock = l;
                eid = srt.epoll_create();
                int ev = SRT_EPOLL_IN | SRT_EPOLL_ERR;
                srt.epoll_add_usock(eid, l, &ev);
                srt_set_state(s, "waiting for receivers on port %d", s->u.port);
            } else {
                srt_set_state(s, "cannot listen on port %d: %s (trying again)", s->u.port, srt.getlasterror_str());
                if (l >= 0)
                    srt.close(l);
                next_try = now + 5000;
            }
        }
        if (s->lsock >= 0) {
            int rd[2], rn = 2;
            if (srt.epoll_wait(eid, rd, &rn, NULL, NULL, 300, NULL, NULL, NULL, NULL) > 0) {
                struct sockaddr_in a;
                int al = sizeof a;
                int c = srt.accept(s->lsock, (struct sockaddr *)&a, &al);
                if (c >= 0)
                    srt_add_peer(s, c, &a);
            }
        } else if (!s->u.listen && !srt_peers(s) && now >= next_try) {
            /* Called again every 2 s: the address is looked up each time (it may be a name, or change). */
            struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
            char port[8];
            snprintf(port, sizeof port, "%d", s->u.port);
            int c = -1;
            next_try = now + 2000;
            if (getaddrinfo(s->u.host, port, &hints, &ai) || !ai) {
                srt_set_state(s, "calling %s: unknown address (trying again)", s->shown);
            } else if ((c = srt.create_socket()) >= 0 && srt_options(s, c) &&
                       !srt.connect(c, ai->ai_addr, (int)ai->ai_addrlen)) {
                srt_add_peer(s, c, (struct sockaddr_in *)ai->ai_addr);
                srt_set_state(s, "%s", "");
                c = -1;
            } else {
                srt_set_state(s, "calling %s: %s (trying again)", s->shown,
                              c < 0 ? "cannot make a socket" : srt.getlasterror_str());
            }
            if (c >= 0)
                srt.close(c);
            if (ai)
                freeaddrinfo(ai);
        } else {
            usleep(200000);
        }
        pthread_mutex_lock(&s->mu);
        for (int i = 0; i < s->npeers;) {
            if (srt.getsockstate(s->peer[i]) > SRTS_CONNECTED)
                srt_drop_peer(s, i, "connection closed");
            else
                i++;
        }
        pthread_mutex_unlock(&s->mu);
    }
    if (eid >= 0)
        srt.epoll_release(eid);
    return NULL;
}

/* PINDI_IN<n>_SRT_URL for input n. False (state: why) if it can't be sent. */
bool srt_open(struct srt_out *s, int n, const char *url, const char *name, bool audio)
{
    memset(s, 0, sizeof *s);
    pthread_mutex_init(&s->mu, NULL);
    s->n = n;
    s->lsock = -1;
    s->audio = audio;
    snprintf(s->name, sizeof s->name, "%s", name);
    const char *err;
    if (!srt_parse(url, &s->u, &err)) {
        LOG("input %d: SRT address not valid: %s", n, err); /* not the address: it may hold the passphrase */
        snprintf(s->state, sizeof s->state, "not sent: the SRT address is not valid (%s)", err);
        return false;
    }
    int k = snprintf(s->shown, sizeof s->shown, "srt://%s:%d", s->u.listen ? "" : s->u.host, s->u.port);
    if (s->u.latency >= 0 && k > 0 && (size_t)k < sizeof s->shown)
        k += snprintf(s->shown + k, sizeof s->shown - (size_t)k, "?latency=%d", s->u.latency);
    if (*s->u.passphrase && k > 0 && (size_t)k < sizeof s->shown)
        snprintf(s->shown + k, sizeof s->shown - (size_t)k, " (encrypted)");
    if (!srt_load()) {
        snprintf(s->state, sizeof s->state, "not sent: SRT needs libsrt (run install.sh with internet access)");
        return false;
    }
    LOG("input %d: H.264 SRT %s %s", n, s->u.listen ? "listening at" : "calling", s->shown);
    s->thr_on = !pthread_create(&s->thr, NULL, srt_thread, s);
    return s->thr_on;
}

void srt_close(struct srt_out *s)
{
    if (s->thr_on) {
        s->quit = true;
        pthread_join(s->thr, NULL);
        s->thr_on = false;
    }
    pthread_mutex_lock(&s->mu);
    while (s->npeers)
        srt_drop_peer(s, 0, "stopped");
    if (s->lsock >= 0)
        srt.close(s->lsock);
    s->lsock = -1;
    pthread_mutex_unlock(&s->mu);
    free(s->pes);
    s->pes = NULL;
    s->pes_cap = 0;
}

/* The status line while sending. */
void srt_status(struct srt_out *s, char *buf, size_t n, double fps)
{
    pthread_mutex_lock(&s->mu);
    if (s->npeers == 1 && !s->u.listen)
        snprintf(buf, n, "sending H.264 SRT to %.80s (%.0f fps)", s->shown, fps);
    else if (s->npeers)
        snprintf(buf, n, "sending H.264 SRT to %d receiver%s on port %d (%.0f fps)", s->npeers,
                 s->npeers == 1 ? "" : "s", s->u.port, fps);
    else if (s->u.listen)
        snprintf(buf, n, "ready: SRT receivers can connect on port %d%s", s->u.port,
                 *s->u.passphrase ? " (encrypted)" : "");
    else
        snprintf(buf, n, "%.120s", *s->state ? s->state : "calling");
    pthread_mutex_unlock(&s->mu);
}
