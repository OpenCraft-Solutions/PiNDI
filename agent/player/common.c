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

/* At most fps pictures a second (fps <= 0: all), on a schedule: due is when the next is due, in microseconds
 * (0: now); now is in milliseconds, of any clock (a sender's timestamps too). One up to a third of a period early
 * still counts, so a stream at that rate keeps every picture through its jitter, while each one taken moves the
 * schedule a whole period on (60p at 30: every other one). More than two periods early (one taken early is
 * up to 4/3 of one), the clock went back (another sender's): the schedule starts again. */
bool rate_ready(uint64_t due, uint64_t now, int fps)
{
    uint64_t p = fps > 0 ? 1000000 / (uint64_t)fps : 0, t = now * 1000;
    return !p || !due || t + p / 3 >= due || t + 2 * p < due;
}

/* A picture was taken at now: the next one's due time, a period on; periods with none skipped, in step. */
void rate_take(uint64_t *due, uint64_t now, int fps)
{
    uint64_t p = fps > 0 ? 1000000 / (uint64_t)fps : 0, t = now * 1000;
    if (!*due || !p || t + 2 * p < *due) {
        *due = t + p;
        return;
    }
    if (t >= *due + p)
        *due += (t - *due) / p * p;
    *due += p;
}

/* rate_ready, and if so rate_take: true, take this one. */
bool rate_due(uint64_t *due, uint64_t now, int fps)
{
    if (!rate_ready(*due, now, fps))
        return false;
    rate_take(due, now, fps);
    return true;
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
