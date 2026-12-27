/* libsrt, loaded at run time; SRT sockets. */
#include "srt_lib.h"
#include "srt_url.h"

#include <dlfcn.h>

struct srt_lib srt = { .mu = PTHREAD_MUTEX_INITIALIZER };

bool srt_load(void)
{
    pthread_mutex_lock(&srt.mu);
    if (!srt.tried) {
        srt.tried = true;
        static const char *const libs[] = { "libsrt-gnutls.so.1.5", "libsrt.so.1.5", "libsrt-openssl.so.1.5",
                                            "libsrt-gnutls.so.1.4", "libsrt.so.1.4" };
        void *lib = NULL;
        for (size_t i = 0; i < sizeof libs / sizeof *libs && !lib; i++)
            if ((lib = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL)))
                snprintf(srt.name, sizeof srt.name, "%s", libs[i]);
#define SRT_SYM(f) (*(void **)&srt.f = lib ? dlsym(lib, "srt_" #f) : NULL)
        srt.ok = SRT_SYM(startup) && SRT_SYM(create_socket) && SRT_SYM(setsockflag) && SRT_SYM(bind) &&
                 SRT_SYM(listen) && SRT_SYM(accept) && SRT_SYM(connect) && SRT_SYM(recvmsg) && SRT_SYM(sendmsg2) &&
                 SRT_SYM(close) && SRT_SYM(getsockstate) && SRT_SYM(getlasterror_str) && SRT_SYM(getlasterror) &&
                 SRT_SYM(epoll_create) && SRT_SYM(epoll_add_usock) && SRT_SYM(epoll_wait) &&
                 SRT_SYM(epoll_release) && SRT_SYM(bstats) && SRT_SYM(setloglevel);
        SRT_SYM(getrejectreason);
        SRT_SYM(rejectreason_str);
#undef SRT_SYM
        if (srt.ok) {
            srt.setloglevel(2); /* LOG_CRIT: failures are logged here, once, not at each try */
            srt.ok = srt.startup() >= 0;
        }
        LOG("srt: %s%s", srt.ok ? "with " : "not available (no libsrt)", srt.ok ? srt.name : "");
    }
    bool ok = srt.ok;
    pthread_mutex_unlock(&srt.mu);
    return ok;
}

/* An SRT socket for u, not blocking: options both ends must agree on, set before connecting. -1 on failure. */
int srt_socket(const struct srt_url *u)
{
    int s = srt.create_socket();
    if (s < 0)
        return -1;
    bool no = false;
    int ms = 3000;
    if (srt.setsockflag(s, SRTO_RCVSYN, &no, sizeof no) < 0 ||
        srt.setsockflag(s, SRTO_CONNTIMEO, &ms, sizeof ms) < 0 ||
        (u->latency >= 0 && srt.setsockflag(s, SRTO_LATENCY, &u->latency, sizeof u->latency) < 0) ||
        (*u->passphrase && srt.setsockflag(s, SRTO_PASSPHRASE, u->passphrase, (int)strlen(u->passphrase)) < 0) ||
        (*u->streamid && !u->listen &&
         srt.setsockflag(s, SRTO_STREAMID, u->streamid, (int)strlen(u->streamid)) < 0)) {
        srt.close(s);
        return -1;
    }
    return s;
}

/* Why a call failed: the sender's rejection (wrong passphrase...), else the last error. */
const char *srt_why(int s)
{
    int r = srt.getrejectreason ? srt.getrejectreason(s) : 0;
    if (r == 6) /* SRT_REJ_BADSECRET */
        return "wrong or missing passphrase";
    if (r == 13) /* SRT_REJ_UNSECURE */
        return "a passphrase is needed on both ends, or neither";
    if (r > 1 && srt.rejectreason_str)
        return srt.rejectreason_str(r);
    return srt.getlasterror_str();
}
