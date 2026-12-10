/* Shared by every part of the player: logging, settings, the clock, the NDI library. */
#include "common.h"

const NDIlib_v6 *ndi;
bool hx_decode; /* the SDK can decode NDI|HX, so a sender may use either codec */
void (*ndi_request_keyframe)(NDIlib_recv_instance_t); /* Advanced SDK only */
volatile sig_atomic_t running = 1;
void on_signal(int sig) { (void)sig; running = 0; }

uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

const char *cfg(const char *key, const char *def)
{
    const char *v = getenv(key);
    return (v && *v) ? v : def;
}

/* Per-output setting: PINDI_OUT<n>_<KEY>, and for output 1 also the older PINDI_<KEY>. */
const char *ocfg(int n, const char *key, const char *def)
{
    char k[64];
    snprintf(k, sizeof k, "PINDI_OUT%d_%s", n, key);
    const char *v = getenv(k);
    if (v && *v)
        return v;
    if (n == 1) {
        snprintf(k, sizeof k, "PINDI_%s", key);
        v = getenv(k);
        if (v && *v)
            return v;
    }
    return def;
}
