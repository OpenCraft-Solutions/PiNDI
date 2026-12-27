/* libsrt, loaded at run time; SRT sockets. */
#ifndef PLAYER_SRT_LIB_H
#define PLAYER_SRT_LIB_H

#include "common.h"

#include <alsa/asoundlib.h>

struct srt_url;

/* libsrt, loaded at run time: SRT is optional (install.sh installs it when it can). */
struct srt_lib {
    pthread_mutex_t mu;
    bool tried, ok;
    char name[32];
    int (*startup)(void);
    int (*create_socket)(void);
    int (*setsockflag)(int s, int opt, const void *val, int len);
    int (*bind)(int s, const struct sockaddr *a, int len);
    int (*listen)(int s, int backlog);
    int (*accept)(int s, struct sockaddr *a, int *len);
    int (*connect)(int s, const struct sockaddr *a, int len);
    int (*recvmsg)(int s, char *buf, int len);
    int (*sendmsg2)(int s, const char *buf, int len, void *mctrl);
    int (*close)(int s);
    int (*getsockstate)(int s);
    const char *(*getlasterror_str)(void);
    int (*getlasterror)(int *errno_loc);
    int (*epoll_create)(void);
    int (*epoll_add_usock)(int eid, int s, const int *events);
    int (*epoll_wait)(int eid, int *rd, int *rn, int *wr, int *wn, int64_t ms, int *lrd, int *lrn, int *lwr,
                      int *lwn);
    int (*epoll_release)(int eid);
    int (*bstats)(int s, void *perf, int clear);
    void (*setloglevel)(int level);
    int (*getrejectreason)(int s);              /* optional (SRT 1.3.4) */
    const char *(*rejectreason_str)(int reason);
};
extern struct srt_lib srt;

bool srt_load(void);

/* The start of SRT_TRACEBSTATS, which has kept its place since SRT 1.3 (only totals are used). */
struct srt_stats_head {
    int64_t ms, sent, recv;
    int snd_loss, rcv_loss, retrans, sent_ack, recv_ack, sent_nak, recv_nak;
    int64_t snd_duration;
    int snd_drop, rcv_drop, rcv_undecrypt;
};

int srt_socket(const struct srt_url *u);
const char *srt_why(int s);

#endif
