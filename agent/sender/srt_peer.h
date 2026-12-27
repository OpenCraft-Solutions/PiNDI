/* SRT receivers (peers): joining, sending, dropping. */
#ifndef SENDER_SRT_PEER_H
#define SENDER_SRT_PEER_H

#include "common.h"

#include "srt_url.h"

struct ts_msg {
    uint8_t b[TS_MSG * 188];
    int n; /* packets in b */
};

struct srt_out {
    int n;                      /* the input */
    struct srt_url u;
    char shown[200];            /* the address for logs and status: without the passphrase */
    char name[128];
    bool audio;
    pthread_t thr;
    bool thr_on;
    volatile bool quit;
    pthread_mutex_t mu;         /* the fields below up to state */
    int lsock;                  /* listener: its socket, -1 */
    int peer[SRT_MAX_PEERS], npeers;
    char peer_s[SRT_MAX_PEERS][48];
    bool joined;                /* a receiver came: force a keyframe */
    uint64_t dropped;           /* messages a receiver's full send buffer didn't take */
    char state[128];            /* why nothing is sent (caller: not connected) */
    struct ts_msg vm, am;       /* the video's, the audio's */
    uint8_t cc_pat, cc_pmt, cc_sdt, cc_v, cc_a;
    uint64_t psi_ms;
    uint8_t *pes;               /* the video PES being sent */
    size_t pes_cap;
    int64_t a_base;             /* audio: capture time (100 ns UTC) of a_frames' frame 0 */
    uint64_t a_frames;
};

void srt_drop_peer(struct srt_out *s, int i, const char *why);
void srt_flush(struct srt_out *s, struct ts_msg *m);
int srt_peers(struct srt_out *s);
bool srt_take_joined(struct srt_out *s);

#endif
