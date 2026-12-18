/* ALSA sound output: opening and sizing a device. */
#include "audio_out.h"
#include "buffer.h"
#include "device.h"
#include "output.h"

#include <alsa/asoundlib.h>

/* ------------------------------------------------------------------ audio (receiver thread) */

void audio_info(struct output *o, const char *fmt, ...)
{
    char buf[sizeof o->au.info], path[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!strcmp(buf, o->au.info))
        return;
    snprintf(o->au.info, sizeof o->au.info, "%s", buf);
    snprintf(path, sizeof path, RUN_DIR "/out%d.audio", o->n);
    char line[sizeof buf + 2];
    snprintf(line, sizeof line, "%s\n", buf);
    write_file_atomic(path, line);
}

void audio_close(struct output *o)
{
    if (o->au.pcm) {
        snd_pcm_drop(o->au.pcm);
        snd_pcm_close(o->au.pcm);
        o->au.pcm = NULL;
    }
    o->au.rate = 0;
    o->au.win_start = 0;
    o->au.pending_drop = 0;
}

/* The monitor's name from its EDID (the 0xFC descriptor), or "". */
static void edid_name(uint32_t conn_id, char *name, size_t n)
{
    name[0] = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, conn_id, DRM_MODE_OBJECT_CONNECTOR);
    for (uint32_t i = 0; props && i < props->count_props && !name[0]; i++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[i]);
        if (p && !strcmp(p->name, "EDID") && props->prop_values[i]) {
            drmModePropertyBlobRes *b = drmModeGetPropertyBlob(drm_fd, (uint32_t)props->prop_values[i]);
            const uint8_t *e = b ? b->data : NULL;
            for (int d = 54; e && b->length >= 128 && d <= 108 && !name[0]; d += 18)
                if (!e[d] && !e[d + 1] && e[d + 3] == 0xfc) {
                    size_t len = 0;
                    while (len < 13 && len + 1 < n && e[d + 5 + len] != '\n')
                        len++;
                    memcpy(name, e + d + 5, len);
                    while (len && name[len - 1] == ' ')
                        len--;
                    name[len] = 0;
                }
            drmModeFreePropertyBlob(b);
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
}

/* Which output each PC sound port went to (card * 64 + device), so two outputs never take the same one. */
static struct { int port, out; } claims[MAX_OUT];
static pthread_mutex_t claims_lock = PTHREAD_MUTEX_INITIALIZER;

static bool claimed_by_other(int port, int out)
{
    for (int i = 0; i < MAX_OUT; i++)
        if (claims[i].out && claims[i].out != out && claims[i].port == port)
            return true;
    return false;
}

static void claim(int port, int out)
{
    int free_slot = -1;
    for (int i = 0; i < MAX_OUT; i++) {
        if (claims[i].out == out) {
            claims[i].port = port;
            return;
        }
        if (!claims[i].out && free_slot < 0)
            free_slot = i;
    }
    if (free_slot >= 0) {
        claims[free_slot].port = port;
        claims[free_slot].out = out;
    }
}

/* A PC's HDMI and DisplayPort sound: each port is a PCM device of an HD-Audio card, with an "ELD" control that
 * names the monitor on it. The port whose monitor has this output's monitor name; when no port names a monitor
 * (some cards and monitors don't), the first one; never another monitor's port, nor one another output took.
 * False if there is none. */
static bool pc_hdmi_device(struct output *o, char *dev, size_t n)
{
    char want[16];
    edid_name(o->conn_id, want, sizeof want);
    int best = 0, best_port = -1;
    bool any_monitor = false;
    pthread_mutex_lock(&claims_lock);
    for (int card = -1; snd_card_next(&card) == 0 && card >= 0;) {
        char hw[16];
        snd_ctl_t *ctl;
        snprintf(hw, sizeof hw, "hw:%d", card);
        if (snd_ctl_open(&ctl, hw, 0) < 0)
            continue;
        snd_ctl_elem_list_t *list;
        snd_ctl_elem_list_alloca(&list);
        if (snd_ctl_elem_list(ctl, list) < 0 ||
            snd_ctl_elem_list_alloc_space(list, snd_ctl_elem_list_get_count(list)) < 0 ||
            snd_ctl_elem_list(ctl, list) < 0) {
            snd_ctl_close(ctl);
            continue;
        }
        for (unsigned i = 0; i < snd_ctl_elem_list_get_used(list); i++) {
            if (snd_ctl_elem_list_get_interface(list, i) != SND_CTL_ELEM_IFACE_PCM ||
                strcmp(snd_ctl_elem_list_get_name(list, i), "ELD"))
                continue;
            snd_ctl_elem_id_t *id;
            snd_ctl_elem_info_t *info;
            snd_ctl_elem_value_t *val;
            snd_ctl_elem_id_alloca(&id);
            snd_ctl_elem_info_alloca(&info);
            snd_ctl_elem_value_alloca(&val);
            snd_ctl_elem_list_get_id(list, i, id);
            snd_ctl_elem_info_set_id(info, id);
            snd_ctl_elem_value_set_id(val, id);
            unsigned len = 0;
            const uint8_t *eld = NULL;
            if (!snd_ctl_elem_info(ctl, info) && !snd_ctl_elem_read(ctl, val)) {
                len = snd_ctl_elem_info_get_count(info);
                eld = snd_ctl_elem_value_get_bytes(val);
            }
            /* ELD: the monitor name's length in byte 4 (low 5 bits), the name from byte 20. */
            char mon[32] = "";
            if (eld && len > 20) {
                unsigned mnl = eld[4] & 0x1f;
                if (mnl > len - 20)
                    mnl = len - 20;
                if (mnl >= sizeof mon)
                    mnl = sizeof mon - 1;
                memcpy(mon, eld + 20, mnl);
                mon[mnl] = 0;
            }
            unsigned pcm = snd_ctl_elem_list_get_device(list, i);
            int port = card * 64 + (int)pcm;
            if (mon[0])
                any_monitor = true;
            if (claimed_by_other(port, o->n))
                continue;
            int score = want[0] && mon[0] && !strcasecmp(want, mon) ? 2 : !mon[0] ? 1 : 0;
            if (score > best) {
                best = score;
                best_port = port;
                snprintf(dev, n, "plughw:%d,%u", card, pcm);
            }
        }
        snd_ctl_elem_list_free_space(list);
        snd_ctl_close(ctl);
        if (best == 2)
            break;
    }
    bool ok = best == 2 || (best == 1 && !any_monitor);
    if (ok)
        claim(best_port, o->n);
    pthread_mutex_unlock(&claims_lock);
    return ok;
}

/* ALSA device for this output: its own HDMI port (Pi 4/5: vc4hdmi0/1, Pi 3: vc4hdmi; a PC: see pc_hdmi_device),
 * or the jack (a PC: its default sound device). "" if a PC has no sound for this screen. */
static void audio_device(struct output *o, char *dev, size_t n)
{
    static int pi = -1;
    if (pi < 0)
        pi = on_pi();
    if (!strcasecmp(o->audio_s, "analog")) {
        snprintf(dev, n, pi ? "plughw:CARD=Headphones,DEV=0" : "default");
        return;
    }
    if (!pi) {
        if (!pc_hdmi_device(o, dev, n))
            dev[0] = 0;
        return;
    }
    int port = 0;
    sscanf(o->conn_name, "HDMI-A-%d", &port);
    char card[32];
    snprintf(card, sizeof card, "vc4hdmi%d", port > 0 ? port - 1 : 0);
    if (snd_card_get_index(card) < 0)
        snprintf(card, sizeof card, "vc4hdmi");
    /* "hdmi:" wraps the IEC958 framing the vc4 HDMI audio needs. */
    snprintf(dev, n, "hdmi:CARD=%s,DEV=0", card);
}

/* After opening or an underrun: queue the target delay as silence, so frames that arrive
 * with some jitter (or in large chunks) find audio still playing. */
void audio_prefill(struct output *o)
{
    static const int16_t zero[2 * 480] = { 0 };
    snd_pcm_uframes_t left = o->au.target;
    while (left > 0) {
        snd_pcm_sframes_t w = snd_pcm_writei(o->au.pcm, zero, left < 480 ? left : 480);
        if (w <= 0)
            break;
        left -= (snd_pcm_uframes_t)w;
    }
}

bool audio_open(struct output *o, int rate)
{
    char dev[64];
    audio_device(o, dev, sizeof dev);
    const char *where = !strcasecmp(o->audio_s, "analog") ? "headphone jack" : "HDMI";
    snd_pcm_t *pcm = NULL;
    snd_pcm_uframes_t buffer = 0, period = 0;
    int target_ms = o->audio_delay_ms;
    int err = dev[0] ? snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK) : -ENODEV;
    if (!err)
        /* Room for the target, the slack and a large NDI audio frame (some senders use 100 ms). */
        err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, rate, 1,
                                 (unsigned)(target_ms + 300) * 1000);
    if (!err)
        err = snd_pcm_get_params(pcm, &buffer, &period);
    if (!err) {
        /* Keep the level just before each write between target and target + slack (see audio_play). */
        snd_pcm_sw_params_t *sw;
        snd_pcm_sw_params_alloca(&sw);
        o->au.target = (snd_pcm_uframes_t)rate * (target_ms + o->au.extra_ms) / 1000;
        o->au.slack = (snd_pcm_uframes_t)rate * 25 / 1000;
        if (o->au.target + o->au.slack > buffer)
            o->au.target = buffer > o->au.slack ? buffer - o->au.slack : buffer / 2;
        err = snd_pcm_sw_params_current(pcm, sw);
        if (!err)
            err = snd_pcm_sw_params_set_start_threshold(pcm, sw, o->au.target);
        if (!err)
            err = snd_pcm_sw_params(pcm, sw);
    }
    if (err) {
        if (pcm)
            snd_pcm_close(pcm);
        if (!dev[0]) { /* retried every 10 s: logged once */
            if (strcmp(o->au.info, "no sound: this screen's port has none"))
                LOG("audio: output %d: no sound port for this screen (its monitor isn't on any)", o->n);
            audio_info(o, "no sound: this screen's port has none");
        } else {
            LOG("audio: output %d: cannot play on %s (%s): %s", o->n, where, dev, snd_strerror(err));
            audio_info(o, "cannot play on the %s: %s", where, snd_strerror(err));
        }
        o->au.retry_at = now_ms() + 10000;
        return false;
    }
    o->au.pcm = pcm;
    o->au.rate = rate;
    audio_prefill(o);
    if (rate != o->au.logged_rate) /* senders that pause their audio reopen often: log once */
        LOG("audio: output %d: %d Hz on %s (%s), %d ms delay", o->n, rate, where, dev, target_ms + o->au.extra_ms);
    o->au.logged_rate = rate;
    return true;
}

/* An underrun: the sender's audio arrives with more jitter than the delay covers. Add 20 ms
 * (up to 300 ms extra) for this source; the web UI shows the delay actually used. */
void audio_grow(struct output *o)
{
    if (o->au.extra_ms >= 300)
        return;
    o->au.extra_ms += 20;
    snd_pcm_uframes_t add = (snd_pcm_uframes_t)o->au.rate * 20 / 1000, buffer, period;
    if (!snd_pcm_get_params(o->au.pcm, &buffer, &period) && o->au.target + add + o->au.slack <= buffer)
        o->au.target += add;
    LOG("audio: output %d: underrun, delay now %d ms", o->n, o->audio_delay_ms + o->au.extra_ms);
}
