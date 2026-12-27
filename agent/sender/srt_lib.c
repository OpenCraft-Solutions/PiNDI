/* libsrt, loaded at run time. */
#include "srt_lib.h"

#include <dlfcn.h>

struct srt_lib srt;
static pthread_mutex_t srt_mu = PTHREAD_MUTEX_INITIALIZER;

bool srt_load(void)
{
    pthread_mutex_lock(&srt_mu);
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
                 SRT_SYM(listen) && SRT_SYM(accept) && SRT_SYM(connect) && SRT_SYM(sendmsg2) && SRT_SYM(recvmsg) &&
                 SRT_SYM(close) && SRT_SYM(getsockstate) && SRT_SYM(getlasterror_str) && SRT_SYM(getlasterror) &&
                 SRT_SYM(epoll_create) && SRT_SYM(epoll_add_usock) && SRT_SYM(epoll_wait) &&
                 SRT_SYM(epoll_release) && SRT_SYM(setloglevel);
#undef SRT_SYM
        if (srt.ok) {
            srt.setloglevel(2); /* LOG_CRIT: failures are logged here, once, not at each try */
            srt.ok = srt.startup() >= 0;
        }
        LOG("SRT %s%s", srt.ok ? "with " : "not available (no libsrt)", srt.ok ? srt.name : "");
    }
    bool ok = srt.ok;
    pthread_mutex_unlock(&srt_mu);
    return ok;
}
