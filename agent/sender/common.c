/* Shared by every part of the sender: logging, settings, the clock, the NDI library. */
#include "common.h"

const NDIlib_v6 *ndi;
volatile sig_atomic_t running = 1;
/* The NDI Advanced SDK's evaluation build said its 30 minutes are up: NDI|HX video stops (audio and
 * Full NDI go on). Only the library's own message tells, so its output is watched (watch_output). */
volatile sig_atomic_t ndi_eval_over;
void on_signal(int sig) { (void)sig; running = 0; }
char serial[64];

uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

const char *icfg(int n, const char *key, const char *def)
{
    char k[64];
    snprintf(k, sizeof k, "PINDI_IN%d_%s", n, key);
    const char *v = getenv(k);
    return (v && *v) ? v : def;
}
