/* An output's settings. */
#include "configure_output.h"
#include "device.h"
#include "output.h"
#include "status.h"

/* Main stream (empty = OUT_<serial>[_n]), source IP and backup of an output. */
void set_target(struct output *o, const char *stream, const char *source_ip, const char *backup)
{
    char def[160];
    if (o->n == 1)
        snprintf(def, sizeof def, "OUT_%s", serial);
    else
        snprintf(def, sizeof def, "OUT_%s_%d", serial, o->n);
    snprintf(o->target, sizeof o->target, "%s", *stream ? stream : def);
    o->alt[0] = 0;
    if (!strcmp(o->target, def)) {
        /* Also accept the serial without leading zeros. */
        const char *s = serial;
        while (*s == '0' && s[1])
            s++;
        if (s != serial) {
            if (o->n == 1)
                snprintf(o->alt, sizeof o->alt, "OUT_%s", s);
            else
                snprintf(o->alt, sizeof o->alt, "OUT_%s_%d", s, o->n);
        }
    }
    snprintf(o->source_ip, sizeof o->source_ip, "%s", source_ip);
    snprintf(o->backup, sizeof o->backup, "%s", backup);
    pthread_mutex_lock(&o->lock); /* for the remote's Next / Previous (CEC thread) */
    snprintf(o->cur_stream, sizeof o->cur_stream, "%s", o->target);
    snprintf(o->cur_ip, sizeof o->cur_ip, "%s", source_ip);
    pthread_mutex_unlock(&o->lock);
}

void configure_output(struct output *o)
{
    set_target(o, ocfg(o->n, "STREAM", ""), ocfg(o->n, "SOURCE_IP", ""), ocfg(o->n, "BACKUP_STREAM", ""));
    snprintf(o->home_stream, sizeof o->home_stream, "%s", ocfg(o->n, "STREAM", ""));
    snprintf(o->home_ip, sizeof o->home_ip, "%s", ocfg(o->n, "SOURCE_IP", ""));
    snprintf(o->home_backup, sizeof o->home_backup, "%s", ocfg(o->n, "BACKUP_STREAM", ""));
    /* A live switch from before a restart: the saved settings win. (The file is the web interface's, in a
     * directory only it can write to: noted, not removed.) */
    char path[64];
    struct stat st;
    snprintf(path, sizeof path, CTL_DIR "/out%d.source", o->n);
    o->source_stale = stat(path, &st) ? 0 : (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
    o->rot_s = ocfg(o->n, "ROTATE", "0");
    o->mirror_s = ocfg(o->n, "MIRROR", "none");
    o->audio_s = ocfg(o->n, "AUDIO", "hdmi");
    o->standby_min = atoi(ocfg(o->n, "STANDBY_MIN", "0"));
    o->cec = !strcmp(ocfg(o->n, "CEC", "0"), "1");
    o->cec_remote = !strcmp(ocfg(o->n, "CEC_REMOTE", "0"), "1"); /* experimental: off unless chosen */
    o->cec_forward = strcmp(ocfg(o->n, "CEC_FORWARD", "1"), "0") != 0;
    snprintf(o->ov_target, sizeof o->ov_target, "%s", ocfg(o->n, "OVERLAY", ""));
    snprintf(o->ov_ip, sizeof o->ov_ip, "%s", ocfg(o->n, "OVERLAY_SOURCE_IP", ""));
    o->brightness = atoi(ocfg(o->n, "BRIGHTNESS", "0"));
    if (o->brightness < -50)
        o->brightness = -50;
    if (o->brightness > 50)
        o->brightness = 50;
    o->audio_delay_ms = atoi(ocfg(o->n, "AUDIO_DELAY_MS", "80"));
    if (o->audio_delay_ms < 20)
        o->audio_delay_ms = 20;
    if (o->audio_delay_ms > 1000)
        o->audio_delay_ms = 1000;
    o->low_delay = !strcmp(ocfg(o->n, "LOW_DELAY", "0"), "1");
    o->pacing = !o->low_delay && !strcmp(ocfg(o->n, "PACING", "fast"), "smooth"); /* experimental: off unless chosen */
    o->disabled = !strcmp(ocfg(o->n, "ENABLED", "1"), "0");
    char shown[sizeof o->target];
    stream_shown(o->target, shown, sizeof shown);
    if (o->disabled)
        LOG("output %d: disabled", o->n);
    else
        LOG("output %d: looking for %s stream %s from %s%s%s", o->n,
            !strncasecmp(o->target, "rtp://", 6) ? "H.264 RTP" : !strncasecmp(o->target, "srt://", 6) ? "SRT" : "NDI",
            shown, *o->source_ip ? o->source_ip : "any host", *o->backup ? ", backup " : "", o->backup);
    if (!o->disabled && *o->ov_target)
        LOG("output %d: overlay %s from %s", o->n, o->ov_target, *o->ov_ip ? o->ov_ip : "any host");
}
