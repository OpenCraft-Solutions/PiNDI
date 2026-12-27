/* Showing one of this device's own capture inputs, straight from pindi-sender's shared memory (local_feed.h). */
#include "local_input.h"
#include "audio_out.h"
#include "audio_play.h"
#include "device.h"
#include "frame.h"
#include "local_feed.h"
#include "output.h"
#include "pacing.h"
#include "play_watch.h"
#include "status.h"

enum { LOCAL_ACAP = 960 }; /* 20 ms per channel */

struct local_play {
    struct output *o;
    int fd;
    uint8_t *map;
    size_t len;
    struct local_feed *lf;
    char src[200];
    uint64_t start, last_seq, last_stats, audio_rd;
    unsigned long shown, torn;
    bool got;
    float *abuf;
};

/* The feed mapped, again when the sender resized its frame slots (a new capture mode). False: it is gone. */
static bool local_map(struct local_play *p)
{
    struct stat st;
    if (fstat(p->fd, &st))
        return false;
    if ((size_t)st.st_size == p->len)
        return true;
    if (p->map)
        munmap(p->map, p->len);
    p->len = (size_t)st.st_size;
    p->map = p->len >= LOCAL_DATA ? mmap(NULL, p->len, PROT_READ | PROT_WRITE, MAP_SHARED, p->fd, 0) : NULL;
    if (p->map == MAP_FAILED)
        p->map = NULL;
    if (!p->map)
        return false;
    p->lf = (struct local_feed *)p->map;
    if (!*p->src) {
        char name[sizeof p->lf->name];
        memcpy(name, p->lf->name, sizeof name);
        name[sizeof name - 1] = 0;
        snprintf(p->src, sizeof p->src, "this device (%s)", name);
        LOG("local: output %d: showing %s straight from the capture input (no NDI)", p->o->n, name);
    }
    return true;
}

static void local_first(struct local_play *p, int w, int h, uint64_t now)
{
    char buf[512], cpath[64];
    snprintf(buf, sizeof buf, "source=%s\ncodec=Direct from the capture input (no NDI)\n", p->src);
    snprintf(cpath, sizeof cpath, RUN_DIR "/out%d.codec", p->o->n);
    write_file_atomic(cpath, buf);
    LOG("local: output %d: first frame after %llu ms (%dx%d)", p->o->n, (unsigned long long)(now - p->start), w, h);
    p->got = true;
}

/* The newest picture, if there is a new one. */
static void local_frame(struct local_play *p, uint64_t now)
{
    struct local_feed *lf = p->lf;
    uint64_t s = LOAD(lf->seq);
    if (!s || s == p->last_seq)
        return;
    p->last_seq = s;
    int slot = (int)(s % LOCAL_SLOTS);
    uint32_t ssz = LOAD(lf->slot_size);
    int w = lf->w, h = lf->h;
    bool is420 = lf->fmt == LOCAL_420P;
    if (LOAD(lf->slot_seq[slot]) != s || w <= 0 || h <= 0 || w > 8192 || h > 8192 || ssz < (uint32_t)w * h * 2 ||
        LOCAL_DATA + (size_t)ssz * LOCAL_SLOTS > p->len)
        return;
    const uint8_t *base = p->map + LOCAL_DATA + (size_t)slot * ssz;
    size_t ysz = (size_t)w * h, csz = is420 ? ysz / 4 : ysz / 2;
    bool ok = post_planar(p->o, base, base + ysz, base + ysz + csz, w, w / 2, w, h, is420, lf->slot_time[slot],
                          clock_us(CLOCK_MONOTONIC));
    if (LOAD(lf->slot_seq[slot]) != s)
        p->torn++; /* overwritten while copying (we fell 4 frames behind): a mixed picture */
    char vid[64];
    snprintf(vid, sizeof vid, "%dx%d %.2f fps", w, h, lf->fps_d ? (double)lf->fps_n / lf->fps_d : 0.0);
    status_set(p->o, ok ? "playing" : "cannot display (format)", p->src, "this device", vid);
    p->shown++;
    if (!p->got)
        local_first(p, w, h, now);
}

/* The input's audio: 48 kHz stereo, played like an NDI stream's. */
static void local_audio(struct local_play *p, uint64_t now)
{
    struct local_feed *lf = p->lf;
    uint64_t wr = LOAD(lf->audio_wr);
    if (!p->audio_rd || wr < p->audio_rd || wr - p->audio_rd > LOCAL_AUDIO / 2)
        p->audio_rd = wr; /* start (or resync) at the newest samples */
    while (p->audio_rd < wr) {
        size_t n = (size_t)(wr - p->audio_rd);
        if (n > LOCAL_ACAP)
            n = LOCAL_ACAP;
        for (size_t i = 0; i < n; i++) {
            size_t at = (size_t)((p->audio_rd + i) % LOCAL_AUDIO) * 2;
            p->abuf[i] = lf->audio[at] / 32768.0f;
            p->abuf[n + i] = lf->audio[at + 1] / 32768.0f;
        }
        NDIlib_audio_frame_v3_t a = {
            .sample_rate = 48000, .no_channels = 2, .no_samples = (int)n,
            .FourCC = NDIlib_FourCC_audio_type_FLTP, .p_data = (uint8_t *)p->abuf,
            .channel_stride_in_bytes = (int)(n * sizeof(float)),
        };
        audio_play(p->o, &a);
        p->audio_rd += n;
    }
    play_no_audio(p->o, p->got, p->start, now);
}

/* Show a local feed until the output's stream is switched (returns switch_poll's result), the
 * sender stops or the display goes away (0). */
int local_play(struct output *o, const char *path, uint64_t *switch_seen, NDIlib_find_instance_t find, bool audio_on,
               int stats_ms)
{
    struct local_play p = { .o = o, .fd = open(path, O_RDWR | O_CLOEXEC) };
    if (p.fd < 0)
        return 0;
    p.start = p.last_stats = now_ms();
    p.abuf = malloc(LOCAL_ACAP * 2 * sizeof(float));
    struct play_watch w = { .switch_seen = switch_seen, .find = find };
    int ret = 0;
    forward_local(o, path, "this device");
    while (running && p.abuf) {
        uint64_t now = now_ms();
        if (!play_watch(o, &w, now, &ret) || !local_map(&p) || LOAD(p.lf->magic) != LOCAL_MAGIC)
            break;
        STORE(p.lf->reader_ms, now); /* the sender decodes only while someone reads */
        uint64_t wms = LOAD(p.lf->writer_ms);
        if (!wms || now - wms > 3000) {
            LOG("local: output %d: %s stopped", o->n, p.src);
            break;
        }
        local_frame(&p, now);
        if (audio_on)
            local_audio(&p, now);
        if (stats_ms > 0 && now - p.last_stats >= (uint64_t)stats_ms) {
            LOG("local: output %d: %lu frames in %.0f s from %s%s", o->n, p.shown, (now - p.last_stats) / 1000.0,
                p.src, p.torn ? " (some overwritten while copying)" : "");
            p.shown = p.torn = 0;
            p.last_stats = now;
        }
        usleep(2000);
    }
    forward_none(o);
    audio_close(o);
    free(p.abuf);
    if (p.map)
        munmap(p.map, p.len);
    close(p.fd);
    return ret;
}
