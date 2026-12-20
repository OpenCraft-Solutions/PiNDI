/* SRT offers: streams other PiNDIs offer, probed. */
#include "srt_offer.h"
#include "local_input.h"
#include "srt_lib.h"
#include "srt_url.h"

#define OFFER_LATENCY_MS 40 /* as pindi-sender's */

/* "<pindi_offer ... srt_port="9101" codec="h264"/>" in a sender's connection metadata -> url: srt://<the NDI
 * stream's IP>:<port>. */
bool offer_parse(const char *md, const char *ndi_url, char *url, size_t n)
{
    const char *p = md ? strstr(md, "<pindi_offer") : NULL;
    if (!p || !ndi_url)
        return false;
    const char *q = strstr(p, "srt_port=\""), *c = strstr(p, "codec=\"");
    int port = q ? atoi(q + 10) : 0;
    if (port < 1 || port > 65535 || (c && strncmp(c + 7, "h264\"", 5)))
        return false;
    char host[INET_ADDRSTRLEN];
    const char *colon = strrchr(ndi_url, ':');
    size_t hl = colon ? (size_t)(colon - ndi_url) : strlen(ndi_url);
    struct in_addr a;
    if (!hl || hl >= sizeof host)
        return false;
    memcpy(host, ndi_url, hl);
    host[hl] = 0;
    if (inet_pton(AF_INET, host, &a) != 1)
        return false;
    /* A local network resends a lost packet within a few ms: 40 ms of SRT latency instead of the default 120
     * (the larger of both ends' counts, and the sender's is 40 too). */
    snprintf(url, n, "srt://%s:%d?latency=%d", host, port, OFFER_LATENCY_MS);
    return true;
}

void *offer_probe_thread(void *arg)
{
    struct offer_probe *p = arg;
    struct srt_url u;
    const char *err;
    int ok = -1;
    if (srt_parse(p->url, &u, &err) && srt_load()) {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
        char port[8];
        snprintf(port, sizeof port, "%d", u.port);
        int s = srt_socket(&u);
        if (s >= 0 && !getaddrinfo(u.host, port, &hints, &ai) && ai &&
            srt.connect(s, ai->ai_addr, (int)ai->ai_addrlen) >= 0) {
            char buf[1500];
            for (int i = 0; i < 60 && ok < 0 && running; i++) {
                int st = srt.getsockstate(s);
                if (st > SRTS_CONNECTED)
                    break;
                if (st == SRTS_CONNECTED && srt.recvmsg(s, buf, sizeof buf) > 0)
                    ok = 1;
                else
                    usleep(50000);
            }
        }
        if (ai)
            freeaddrinfo(ai);
        if (s >= 0)
            srt.close(s);
    }
    STORE(p->result, ok);
    return NULL;
}

/* The probe's answer once it has one (and the thread is joined): 1 or -1; 0 while it runs or there is none. */
int offer_probe_reap(struct offer_probe *p)
{
    if (!p->on || !LOAD(p->result))
        return 0;
    pthread_join(p->thr, NULL);
    p->on = false;
    return p->result;
}
