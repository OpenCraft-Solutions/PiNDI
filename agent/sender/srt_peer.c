/* SRT receivers (peers): joining, sending, dropping. */
#include "srt_peer.h"
#include "srt_lib.h"
#include "srt_url.h"

void srt_drop_peer(struct srt_out *s, int i, const char *why)
{
    LOG("input %d: SRT: receiver %s left (%s)", s->n, s->peer_s[i], why);
    srt.close(s->peer[i]);
    s->npeers--;
    s->peer[i] = s->peer[s->npeers];
    memcpy(s->peer_s[i], s->peer_s[s->npeers], sizeof s->peer_s[i]);
}

/* The message's packets to every receiver. Sockets don't block: a receiver that can't keep up loses
 * what doesn't fit its send buffer (live mode), the others carry on. */
void srt_flush(struct srt_out *s, struct ts_msg *m)
{
    if (!m->n)
        return;
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < s->npeers;) {
        if (srt.sendmsg2(s->peer[i], (const char *)m->b, m->n * 188, NULL) < 0) {
            if (srt.getlasterror(NULL) / 1000 == SRT_EAGAIN_MAJOR) {
                s->dropped++;
            } else {
                srt_drop_peer(s, i, srt.getlasterror_str());
                continue;
            }
        }
        i++;
    }
    pthread_mutex_unlock(&s->mu);
    m->n = 0;
}

int srt_peers(struct srt_out *s)
{
    pthread_mutex_lock(&s->mu);
    int n = s->npeers;
    pthread_mutex_unlock(&s->mu);
    return n;
}

/* Did a receiver come since the last call? (Then a keyframe is wanted.) */
bool srt_take_joined(struct srt_out *s)
{
    pthread_mutex_lock(&s->mu);
    bool j = s->joined;
    s->joined = false;
    pthread_mutex_unlock(&s->mu);
    return j;
}
