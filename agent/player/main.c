/*
 * pindi-player - PiNDI splash screen + NDI receiver, one per display output.
 *
 * Owns the HDMI outputs through DRM/KMS from early boot. For every output:
 *   - shows the splash image with the IP (bottom left) and serial (bottom right)
 *   - finds its NDI stream (output 1: OUT_<serial>, output 2: OUT_<serial>_2, ...)
 *   - displays it full screen through the hardware scaler
 *   - falls back to the splash whenever the stream is lost, and reconnects
 *
 * Threads: one NDI receiver per output; the main thread does all KMS work with
 * non-blocking atomic commits, so outputs never wait on each other's vsync.
 * Works on the Pi 3 (vc4), Pi 4 and Pi 5: the video pixel format is chosen from
 * what each output's plane supports (UYVY, else NV16, else RGB).
 *
 * Settings come from the environment (see /etc/default/pindi).
 */
#include "common.h"
#include "buffer.h"
#include "cec.h"
#include "configure_output.h"
#include "device.h"
#include "display.h"
#include "image.h"
#include "latency.h"
#include "mix_state.h"
#include "mixer_start.h"
#include "ndi_lib.h"
#include "ndi_out.h"
#include "output.h"
#include "output_power.h"
#include "output_service.h"
#include "overlay_rx.h"
#include "pacing.h"
#include "receiver.h"
#include "source_switch.h"
#include "splash.h"
#include "status.h"
#include "text.h"
#include "thumb.h"

#include <drm_fourcc.h>
#include <malloc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <linux/cec.h>

static void start_receivers(void)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        /* An output with a mixer role is fed by the mixer's threads (mix_start), not a receiver of its own. */
        if (!o->mix_role && !o->thr_started && !pthread_create(&o->thr, NULL, receiver, o))
            o->thr_started = true;
        if (!*o->ov_target || o->disabled || o->ov_thr_started)
            continue;
        if (!o->ov_plane && !o->ov_soft)
            ov_status(o, "off: no free display plane for it", "", "");
        else if (!pthread_create(&o->ov_thr, NULL, ov_thread, o))
            o->ov_thr_started = true;
    }
    mix_start();
}

/* The screens turned on or off from the web interface or the API: CTL_DIR/out<n>.power says "off" (anything else,
 * or no file, is on). Read about once a second; the file stays until the next boot, so a player restart keeps it. */
static void power_poll(void)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        char path[64], buf[8] = "";
        snprintf(path, sizeof path, CTL_DIR "/out%d.power", o->n);
        FILE *f = fopen(path, "r");
        if (f) {
            if (!fgets(buf, sizeof buf, f))
                buf[0] = 0;
            fclose(f);
        }
        bool off = !strncmp(buf, "off", 3);
        if (off != o->power_off) {
            LOG("display: output %d: turned %s from the web interface", o->n, off ? "off" : "on");
            o->power_off = off;
        }
    }
}

/* Turned off: the TV to standby over HDMI-CEC, and the signal off (a monitor without CEC sleeps too), until turned
 * on again; our stream and Identify don't wake it. An output the mixer uses keeps its signal (CEC only). Turned on:
 * the signal back, and the TV woken and switched to us. */
static bool power_service(struct output *o)
{
    if (o->power_off) {
        if (!o->power_sent) {
            cec_power(o, false);
            o->power_sent = true;
        }
        if (o->active && o->mix_role == MIX_NONE) {
            output_disable(o);
            o->standby = true;
        }
        pthread_mutex_lock(&o->lock);
        o->wake_request = false;
        pthread_mutex_unlock(&o->lock);
        return true;
    }
    if (o->power_sent) {
        o->power_sent = false;
        cec_power(o, true);
        if (o->standby) {
            o->standby = false;
            o->enable_retry_at = 0;
            if (!output_enable(o))
                o->enable_retry_at = now_ms() + 5000;
        }
    }
    return false;
}

/* Display standby: signal off after standby_min minutes of splash; back on when the receiver
 * sees our stream (wake_request) or for Identify. */
static void standby_service(struct output *o)
{
    if (power_service(o))
        return;
    pthread_mutex_lock(&o->lock);
    bool wake_req = o->wake_request || o->identify;
    o->wake_request = false;
    pthread_mutex_unlock(&o->lock);
    if (o->standby) {
        if (wake_req) {
            LOG("display: output %d: waking up from standby", o->n);
            cec_send(o, "--image-view-on", CEC_TX_WAKE);
            o->standby = false;
            o->enable_retry_at = 0;
            if (!output_enable(o))
                o->enable_retry_at = now_ms() + 5000;
        }
        return;
    }
    pthread_mutex_lock(&o->lock);
    bool held = o->hold != HOLD_NONE; /* the remote's Blank or Splash was chosen: not "no video" */
    pthread_mutex_unlock(&o->lock);
    if (o->active && o->standby_min > 0 && o->splash_since && !o->identify && !held && o->pending == P_NONE &&
        now_ms() - o->splash_since > (uint64_t)o->standby_min * 60000) {
        LOG("display: output %d: no video for %d min, display off (standby)", o->n, o->standby_min);
        cec_send(o, "--standby", CEC_TX_STANDBY);
        output_disable(o);
        o->standby = true;
        pthread_mutex_lock(&o->lock);
        o->wake_request = false;
        pthread_mutex_unlock(&o->lock);
    }
}

/* A PC: some screens and adapters (DisplayPort to VGA) don't signal being plugged in, so the outputs without a
 * screen are probed every 5 s. Here, not on the main thread: a probe reads EDID over DDC, which takes a while. The
 * main loop (hotplug_poll) sees the result in the connector's current state. The outputs' flags are only read,
 * and a stale one costs one probe more or less. */
static void *probe_thread(void *arg)
{
    (void)arg;
    while (running) {
        sleep(5);
        for (int i = 0; i < nout && running; i++) {
            const struct output *o = &outs[i];
            if (!o->disabled && !o->active && !o->standby)
                drmModeFreeConnector(drmModeGetConnector(drm_fd, o->conn_id));
        }
    }
    return NULL;
}

static void probe_start(void)
{
    static bool started;
    pthread_t t;
    if (!started && !pthread_create(&t, NULL, probe_thread, NULL)) {
        pthread_detach(t);
        started = true;
    }
}

/* Called about once a second: follows HDMI hotplug on every output. */
static void hotplug_poll(void)
{
    for (int i = 0; i < nout; i++) {
        struct output *o = &outs[i];
        if (o->pending != P_NONE || o->disabled)
            continue;
        drmModeConnector *c = drmModeGetConnectorCurrent(drm_fd, o->conn_id);
        if (!c && errno == ENODEV) { /* the device went (a firmware framebuffer the real driver replaced) */
            LOG("display: the display device went away: restarting");
            running = 0;
            return;
        }
        bool connected = c && c->connection == DRM_MODE_CONNECTED;
        drmModeFreeConnector(c);
        if (connected && !o->active && !o->standby && !(o->power_off && o->mix_role == MIX_NONE)) {
            /* A monitor that can't be set up (bad EDID, unsupported mode): retry every 5 s, not every second. */
            if (now_ms() >= o->enable_retry_at && !output_enable(o))
                o->enable_retry_at = now_ms() + 5000;
        } else if (!connected && o->active) {
            LOG("display: output %d: monitor disconnected", o->n);
            output_disable(o);
        } else if (!connected && o->standby) {
            o->standby = false; /* unplugged while asleep: a new monitor starts normally */
        }
        standby_service(o);
    }
    outputs_publish();
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    /* A PC: a few malloc arenas, not glibc's 8 per core (the NDI library has threads for each stream, and each
     * arena keeps the frames freed in it), and big blocks (frames) mapped on their own, so memory freed goes back
     * at once. A third less memory with ten sources. */
    if (!on_pi()) {
        mallopt(M_ARENA_MAX, 4);
        mallopt(M_MMAP_THRESHOLD, 1 << 20);
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN); /* auto-reap modprobe */

    start_ms = now_ms();
    read_serial(serial, sizeof serial);
    mkdir(RUN_DIR, 0755);
    if (pipe2(wake_pipe, O_CLOEXEC | O_NONBLOCK)) {
        LOG("pipe: %s", strerror(errno));
        return 1;
    }

    /* Splash first - everything else can wait. (pindi.service loads the display drivers early,
     * as root: the player itself runs unprivileged.) */
    if (load_jpeg(cfg("PINDI_SPLASH", "/usr/share/pindi/splash.jpg"), &splash_img))
        trim_edges(&splash_img, image_bg(&splash_img));
    splash_info = strcmp(cfg("PINDI_SPLASH_INFO", "1"), "0") != 0;
    font_ok = !FT_Init_FreeType(&ft) &&
              !FT_New_Face(ft, cfg("PINDI_FONT", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"), 0, &face);
    if (!font_ok)
        LOG("text: font not available, splash will have no text");

    /* A Pi: its own display driver (vc4) first, given 30 s to appear; a PC: any, 10 s (it may have none). */
    bool pi = on_pi();
    while (running && drm_fd < 0 && now_ms() - start_ms < (pi ? 30000 : 10000)) {
        if (!display_open(!pi || now_ms() - start_ms > 10000, now_ms() - start_ms > 8000))
            usleep(50000);
    }
    if (drm_fd >= 0) {
        discover_outputs();
        for (int i = 0; i < nout; i++) {
            configure_output(&outs[i]);
            if (outs[i].disabled) {
                output_off(&outs[i]);
                continue;
            }
            drmModeConnector *c = drmModeGetConnectorCurrent(drm_fd, outs[i].conn_id);
            if (c && c->connection == DRM_MODE_CONNECTED)
                output_enable(&outs[i]);
            drmModeFreeConnector(c);
        }
        configure_mixer(); /* after every output is configured: it sets the roles */
        outputs_publish();
        if (!pi)
            probe_start();
        LOG("splash up after %llu ms (%d output%s)", (unsigned long long)(now_ms() - start_ms), nout,
            nout == 1 ? "" : "s");
    } else {
        LOG("display: no KMS device found");
        /* No screens (a PC without graphics, a virtual machine): the mixer still runs, NDI in and out. A display
         * that turns up later is set up then (below), but shows the mixer only after a restart. */
        configure_mixer();
        outputs_publish();
    }

    pthread_t thumb_thr;
    bool thumb_ok = !pthread_create(&thumb_thr, NULL, thumb_thread, NULL);
    bool ndi_ok = load_ndi();
    if (ndi_ok)
        start_receivers();
    cec_start();

    drmEventContext ev = { .version = 4, .page_flip_handler2 = on_flip, .sequence_handler = on_vblank };
    uint64_t last_poll = now_ms(), last_ip = 0;
    char ip[64] = "";

    while (running) {
        struct pollfd pfd[2] = { { .fd = wake_pipe[0], .events = POLLIN }, { .fd = drm_fd, .events = POLLIN } };
        int n = poll(pfd, drm_fd >= 0 ? 2 : 1, 200);
        if (n > 0 && (pfd[0].revents & POLLIN)) {
            char drain[64];
            while (read(wake_pipe[0], drain, sizeof drain) > 0) { }
        }
        if (n > 0 && drm_fd >= 0 && (pfd[1].revents & POLLIN))
            drmHandleEvent(drm_fd, &ev);

        for (int i = 0; i < nout; i++)
            output_service(&outs[i]);

        uint64_t now = now_ms();
        for (int i = 0; i < nout; i++)
            latency_publish(&outs[i], now);
        if (drm_fd < 0 && now - last_poll >= 1000) {
            /* Display driver appeared late: set up now. Not under a running mixer (its threads use the outputs):
             * the player restarts instead, and systemd starts it again with the display. */
            last_poll = now;
            if (mix.on && display_open(true, true)) {
                LOG("display: a display turned up: restarting to show the mixer on it");
                running = 0;
                break;
            }
            if (!mix.on && display_open(true, true)) {
                discover_outputs();
                if (!pi)
                    probe_start();
                for (int i = 0; i < nout; i++)
                    configure_output(&outs[i]);
                configure_mixer();
                if (ndi_ok)
                    start_receivers();
                cec_start();
            }
        }
        if (drm_fd >= 0 && now - last_poll >= 1000) {
            last_poll = now;
            power_poll();
            hotplug_poll();
        }
        if (now - last_ip >= 1000) {
            last_ip = now;
            read_ip(ip, sizeof ip);
            identify_poll(ip);
        }
        for (int i = 0; i < nout; i++)
            splash_update_text(&outs[i], ip, false); /* only redraws on a change */
    }

    LOG("shutting down");
    for (int i = 0; i < nout; i++) {
        if (outs[i].thr_started)
            pthread_join(outs[i].thr, NULL);
        if (outs[i].ov_thr_started)
            pthread_join(outs[i].ov_thr, NULL);
    }
    if (mix.av_started)
        pthread_join(mix.av_thr, NULL);
    if (mix.mv_started)
        pthread_join(mix.mv_thr, NULL);
    if (mix.deck_started)
        pthread_join(mix.deck_thr, NULL);
    if (mix.keys_started)
        pthread_join(mix.keys_thr, NULL);
    for (int i = 0; i < 3; i++)
        ndi_out_stop(&mix.ndi[i]);
    if (thumb_ok)
        pthread_join(thumb_thr, NULL);
    for (int i = 0; i < nout; i++)
        if (outs[i].cec_thr_started)
            pthread_join(outs[i].cec_thr, NULL);
    if (ndi_ok)
        ndi->destroy();
    for (int i = 0; i < nout; i++)
        if (outs[i].active)
            output_disable(&outs[i]);
    if (drm_fd >= 0)
        close(drm_fd);
    return 0;
}
