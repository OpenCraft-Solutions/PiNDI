/* libsrt, loaded at run time. */
#ifndef SENDER_SRT_LIB_H
#define SENDER_SRT_LIB_H

#include "common.h"

/* libsrt, loaded at run time: SRT is optional (install.sh installs it when it can). */
struct srt_lib {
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
    void (*setloglevel)(int level);
};
extern struct srt_lib srt;

bool srt_load(void);

#endif
