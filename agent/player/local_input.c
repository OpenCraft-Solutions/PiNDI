/* This device's own capture inputs, read from the sender's shared memory. */
#include "local_input.h"
#include "audio_out.h"
#include "audio_play.h"
#include "device.h"
#include "frame.h"
#include "output.h"
#include "pacing.h"
#include "source_switch.h"
#include "status.h"

/* ------------------------------------------------------------------ this device's own capture inputs */

/* pindi-sender publishes each input's pictures and audio in /run/pindi/in<n>.local. An output showing
 * one of them reads it from there: no NDI encoding and decoding on the same Pi (a Pi 3 can't do both
 * at 1080p60). Keep in sync with sender/local_feed.[ch]. */
#define LOCAL_MAGIC 0x4c444e50 /* "PNDL" */
#define LOCAL_SLOTS 4
#define LOCAL_AUDIO 32768
#define LOCAL_DATA 262144
enum { LOCAL_422P = 1, LOCAL_420P = 2 };

struct local_feed {
    uint32_t magic, version;
    char name[128];
    int32_t w, h, fps_n, fps_d;
    uint32_t fmt, slot_size;
    uint64_t seq;
    uint64_t slot_seq[LOCAL_SLOTS];
    int64_t slot_time[LOCAL_SLOTS];
    uint64_t writer_ms, reader_ms;
    uint64_t audio_wr;
    int16_t audio[LOCAL_AUDIO * 2];
};

/* Empty, 127.0.0.1 or one of this device's addresses. */
static bool ip_is_local(const char *ip)
{
    if (!*ip || !strcmp(ip, "127.0.0.1"))
        return true;
    struct ifaddrs *ifa, *p;
    bool local = false;
    if (getifaddrs(&ifa))
        return false;
    for (p = ifa; p && !local; p = p->ifa_next) {
        char a[INET_ADDRSTRLEN];
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET &&
            inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, a, sizeof a))
            local = !strcmp(a, ip);
    }
    freeifaddrs(ifa);
    return local;
}

/* The live local feed the output's stream names: its path in path, else false. */
bool local_find(struct output *o, char *path, size_t n)
{
    if (!*o->target || !ip_is_local(o->source_ip))
        return false;
    for (int i = 1; i <= 8; i++) {
        char p[64], full[160];
        struct local_feed hdr;
        snprintf(p, sizeof p, RUN_DIR "/in%d.local", i);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t r = pread(fd, &hdr, offsetof(struct local_feed, audio), 0);
        close(fd);
        if (r != (ssize_t)offsetof(struct local_feed, audio) || hdr.magic != LOCAL_MAGIC || !hdr.writer_ms ||
            now_ms() - hdr.writer_ms > 3000)
            continue;
        hdr.name[sizeof hdr.name - 1] = 0;
        snprintf(full, sizeof full, "LOCAL (%s)", hdr.name);
        if (name_matches(full, o->target, o->alt)) {
            snprintf(path, n, "%s", p);
            return true;
        }
    }
    return false;
}

/* Show a local feed until the output's stream is switched (returns switch_poll's result), the
 * sender stops or the display goes away (0). */
int local_play(struct output *o, const char *path, uint64_t *switch_seen, NDIlib_find_instance_t find,
                      bool audio_on, int stats_ms)
{
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return 0;
    uint8_t *map = NULL;
    size_t len = 0;
    struct local_feed *lf = NULL;
    char src[200] = "";
    uint64_t start = now_ms(), last_seq = 0, last_switch = 0, last_sources = 0, last_stats = start, audio_rd = 0;
    unsigned long shown = 0, torn = 0;
    bool got = false;
    float *abuf = malloc(960 * 2 * sizeof(float));
    int ret = 0;
    while (running && abuf) {
        uint64_t now = now_ms();
        pthread_mutex_lock(&o->lock);
        bool usable = o->usable;
        pthread_mutex_unlock(&o->lock);
        if (!usable)
            break;
        if (now - last_switch >= 300) {
            last_switch = now;
            if ((ret = switch_poll(o, switch_seen)))
                break;
        }
        if (find && sources_owner(o) && now - last_sources >= 2000) {
            uint32_t count = 0;
            const NDIlib_source_t *srcs = ndi->find_get_current_sources(find, &count);
            sources_publish(srcs, count);
            last_sources = now;
        }
        struct stat st;
        if (fstat(fd, &st))
            break;
        if ((size_t)st.st_size != len) { /* new capture mode: the sender resized the frame slots */
            if (map)
                munmap(map, len);
            len = (size_t)st.st_size;
            map = len >= LOCAL_DATA ? mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : NULL;
            if (map == MAP_FAILED)
                map = NULL;
            if (!map)
                break;
            lf = (struct local_feed *)map;
            if (!*src) {
                char name[sizeof lf->name];
                memcpy(name, lf->name, sizeof name);
                name[sizeof name - 1] = 0;
                snprintf(src, sizeof src, "this device (%s)", name);
                LOG("local: output %d: showing %s straight from the capture input (no NDI)", o->n, name);
            }
        }
        if (LOAD(lf->magic) != LOCAL_MAGIC)
            break;
        STORE(lf->reader_ms, now); /* the sender decodes only while someone reads */
        uint64_t wms = LOAD(lf->writer_ms);
        if (!wms || now - wms > 3000) {
            LOG("local: output %d: %s stopped", o->n, src);
            break;
        }

        uint64_t s = LOAD(lf->seq);
        if (s && s != last_seq) {
            last_seq = s;
            int slot = (int)(s % LOCAL_SLOTS);
            uint32_t ssz = LOAD(lf->slot_size);
            int w = lf->w, h = lf->h;
            bool is420 = lf->fmt == LOCAL_420P;
            if (LOAD(lf->slot_seq[slot]) == s && w > 0 && h > 0 && w <= 8192 && h <= 8192 &&
                ssz >= (uint32_t)w * h * 2 &&
                LOCAL_DATA + (size_t)ssz * LOCAL_SLOTS <= len) {
                const uint8_t *base = map + LOCAL_DATA + (size_t)slot * ssz;
                size_t ysz = (size_t)w * h, csz = is420 ? ysz / 4 : ysz / 2;
                bool ok = post_planar(o, base, base + ysz, base + ysz + csz, w, w / 2, w, h, is420,
                                      lf->slot_time[slot], clock_us(CLOCK_MONOTONIC));
                if (LOAD(lf->slot_seq[slot]) != s)
                    torn++; /* overwritten while copying (we fell 4 frames behind): a mixed picture */
                char vid[64];
                snprintf(vid, sizeof vid, "%dx%d %.2f fps", w, h, lf->fps_d ? (double)lf->fps_n / lf->fps_d : 0.0);
                status_set(o, ok ? "playing" : "cannot display (format)", src, "this device", vid);
                shown++;
                if (!got) {
                    char buf[512], cpath[64];
                    snprintf(buf, sizeof buf, "source=%s\ncodec=Direct from the capture input (no NDI)\n", src);
                    snprintf(cpath, sizeof cpath, RUN_DIR "/out%d.codec", o->n);
                    write_file_atomic(cpath, buf);
                    LOG("local: output %d: first frame after %llu ms (%dx%d)", o->n,
                        (unsigned long long)(now - start), w, h);
                    got = true;
                }
            }
        }

        if (audio_on) { /* the input's audio: 48 kHz stereo, played like an NDI stream's */
            uint64_t wr = LOAD(lf->audio_wr);
            if (!audio_rd || wr < audio_rd || wr - audio_rd > LOCAL_AUDIO / 2)
                audio_rd = wr; /* start (or resync) at the newest samples */
            while (audio_rd < wr) {
                size_t n = (size_t)(wr - audio_rd);
                if (n > 960)
                    n = 960;
                for (size_t i = 0; i < n; i++) {
                    size_t at = (size_t)((audio_rd + i) % LOCAL_AUDIO) * 2;
                    abuf[i] = lf->audio[at] / 32768.0f;
                    abuf[n + i] = lf->audio[at + 1] / 32768.0f;
                }
                NDIlib_audio_frame_v3_t a = {
                    .sample_rate = 48000, .no_channels = 2, .no_samples = (int)n,
                    .FourCC = NDIlib_FourCC_audio_type_FLTP, .p_data = (uint8_t *)abuf,
                    .channel_stride_in_bytes = (int)(n * sizeof(float)),
                };
                audio_play(o, &a);
                audio_rd += n;
            }
            /* last_frame can be a millisecond after now (audio_play reads the clock itself), so no
             * now - last_frame here: it would wrap and close the audio after any frame. */
            if (got && o->au.last_frame + 3000 < now && now - start > 3000 && o->au.pcm) {
                audio_close(o);
                audio_info(o, "no audio in this stream");
            }
        }

        if (stats_ms > 0 && now - last_stats >= (uint64_t)stats_ms) {
            LOG("local: output %d: %lu frames in %.0f s from %s%s", o->n, shown, (now - last_stats) / 1000.0, src,
                torn ? " (some overwritten while copying)" : "");
            shown = torn = 0;
            last_stats = now;
        }
        usleep(2000);
    }
    audio_close(o);
    free(abuf);
    if (map)
        munmap(map, len);
    close(fd);
    return ret;
}
