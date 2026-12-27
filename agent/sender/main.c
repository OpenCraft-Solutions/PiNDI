/*
 * pindi-sender - PiNDI outgoing NDI (or H.264 RTP, SRT) streams from USB (UVC) HDMI capture devices and
 * CSI-2 HDMI bridges (TC358743 on a camera connector).
 *
 * Nothing is sent unless configured (web UI, Inputs tab):
 *   PINDI_IN<n>_ENABLED=1
 *   PINDI_IN<n>_DEVICE=/dev/v4l/by-id/...      stable device path (a CSI-2 bridge: its receiver's video node,
 *                                              e.g. /dev/v4l/by-path/platform-1f00110000.csi-video-index0)
 *   PINDI_IN<n>_NAME=IN_<serial>               NDI stream name (default IN_<serial>[_n])
 *   PINDI_IN<n>_MODE="MJPG 1920x1080@30"       optional, else the best mode up to 1080p30
 *   PINDI_IN<n>_AUDIO=auto                     the device's own USB audio (default; a CSI-2 bridge: its sound
 *                                              over I2S when PINDI_CSI_AUDIO names its connector), or off
 *   PINDI_IN<n>_AUDIO_SYNC=off                 send the audio as the device's clock delivers it (default:
 *                                              kept in step with this Pi's clock)
 *   PINDI_IN<n>_CODEC=speedhq                  Full NDI (default), hx (NDI|HX), rtp (H.264 over RTP, no NDI)
 *                                              or srt (H.264 in MPEG-TS over SRT, no NDI)
 *   PINDI_IN<n>_RTP_DEST=239.255.0.1:5004      rtp: where to send it (unicast or multicast address and port)
 *   PINDI_IN<n>_SRT_URL=srt://:9000            srt: listen on that port, or srt://host:port to call a receiver;
 *                                              ?passphrase=...&latency=<ms>&streamid=... (as for ffmpeg)
 *   PINDI_IN<n>_KBPS=                          rtp, srt: video bit rate in kbit/s (default: about 6 Mbit/s at
 *                                              1080p30)
 *   PINDI_IN<n>_ANTIFLICKER=60                 USB cameras: their anti-flicker (off, 50, 60, auto); empty = leave
 *   PINDI_IN<n>_SHUTTER=60                     USB cameras: shutter 1/60 s (any 1/x), auto; empty = leave
 *   PINDI_IN<n>_DEFLICKER=off                  fast, slow or veryslow: even out LED flicker in the picture
 *   PINDI_IN<n>_DEFLICKER_STRENGTH=normal      strong or max: for deep flicker (camera_flicker, df_turn)
 *   PINDI_IN<n>_REMOTE=                        the remotes of TVs showing it control the device (cec_out.c):
 *                                              bluetooth (pindi-bt-remote), cec (PINDI_IN<n>_CEC=/dev/serial/
 *                                              by-id/..., a USB-CEC adapter); empty = off
 *   PINDI_IN<n>_TALLY=                         its address in a switcher's TSL UMD tally (tally_net.c, also for
 *                                              PINDI_TALLY_PORT, _FROM and _PROGRAM)
 *   PINDI_IN<n>_LED_RED=, _LED_GREEN=, _LED_BLUE=   tally light: GPIO numbers of an RGB LED (tally.c)
 *   PINDI_IN<n>_LED_COMMON=cathode             anode: the LED's common leg is on 3.3 V
 *
 * One thread per input: V4L2 capture -> decode workers (MJPEG decode straight to YUV, two threads
 * at HD) -> NDI send, and one for its audio: ALSA capture (48 kHz stereo) -> NDI send.
 * Status for the web UI in /run/pindi/in<n>.status; a preview in in<n>.jpg while the web UI asks for one.
 *
 * The decoded pictures and the audio are also published in shared memory (/run/pindi/in<n>.local,
 * struct local_feed). pindi-player shows an input of this device from there instead of receiving it
 * over NDI: no NDI encoding and decoding on the same Pi, which a Pi 3 cannot do at 1080p60.
 */
#include "common.h"
#include "capture_mode.h"
#include "cec_out.h"
#include "device.h"
#include "eval_watch.h"
#include "hwenc.h"
#include "input.h"
#include "input_thread.h"
#include "local_feed.h"
#include "tally.h"
#include "tally_net.h"
#include "thumb.h"

#include <dlfcn.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    watch_output();
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN); /* cec-client may end while we write to it */
    read_serial();
    mkdir(RUN_DIR, 0755);

    struct input ins[MAX_IN];
    int nin = 0;
    for (int n = 1; n <= MAX_IN; n++) {
        char path[64];
        snprintf(path, sizeof path, RUN_DIR "/in%d.status", n);
        unlink(path);
        snprintf(path, sizeof path, RUN_DIR "/in%d.sdp", n);
        unlink(path);
        snprintf(path, sizeof path, RUN_DIR "/in%d.cec", n);
        unlink(path);
        thumb_unlink(n);
        if (strcmp(icfg(n, "ENABLED", "0"), "1") || !*icfg(n, "DEVICE", ""))
            continue;
        struct input *in = &ins[nin++];
        memset(in, 0, sizeof *in);
        in->n = n;
        snprintf(in->device, sizeof in->device, "%s", icfg(n, "DEVICE", ""));
        char def[96];
        if (n == 1)
            snprintf(def, sizeof def, "IN_%s", serial);
        else
            snprintf(def, sizeof def, "IN_%s_%d", serial, n);
        snprintf(in->name, sizeof in->name, "%s", icfg(n, "NAME", def));
        snprintf(in->mode_s, sizeof in->mode_s, "%s", icfg(n, "MODE", ""));
        in->audio_on = strcasecmp(icfg(n, "AUDIO", "auto"), "off") != 0;
        in->audio_sync = strcasecmp(icfg(n, "AUDIO_SYNC", "on"), "off") != 0;
        const char *codec = icfg(n, "CODEC", "speedhq");
        in->hx = !strcasecmp(codec, "hx");
        in->rtp = !strcasecmp(codec, "rtp");
        in->srt = !strcasecmp(codec, "srt");
        in->offer = !in->rtp && !in->srt && strcasecmp(icfg(n, "OFFER_SRT", "auto"), "off") != 0;
        snprintf(in->rtp_dest, sizeof in->rtp_dest, "%s", icfg(n, "RTP_DEST", ""));
        snprintf(in->srt_url, sizeof in->srt_url, "%s", icfg(n, "SRT_URL", ""));
        in->kbps = atoi(icfg(n, "KBPS", "0"));
        if (in->kbps < 0)
            in->kbps = 0;
        if (in->kbps > 25000) /* the encoder's limit */
            in->kbps = 25000;
        in->video_range = !strcasecmp(icfg(n, "RANGE", "full"), "video");
        const char *af = icfg(n, "ANTIFLICKER", "");
        in->antiflicker = !strcasecmp(af, "off") ? 0 : !strcmp(af, "50") ? 1 : !strcmp(af, "60") ? 2
                        : !strcasecmp(af, "auto") ? 3 : -1;
        const char *sh = icfg(n, "SHUTTER", "");
        in->shutter = !strcasecmp(sh, "auto") ? 0 : atoi(sh) >= 1 && atoi(sh) <= 10000 ? atoi(sh) : -1;
        const char *df = icfg(n, "DEFLICKER", "off");
        in->deflicker_ms = !strcasecmp(df, "fast") ? 250 : !strcasecmp(df, "slow") ? 1500
                         : !strcasecmp(df, "veryslow") ? 3000 : 0;
        const char *dfs = icfg(n, "DEFLICKER_STRENGTH", "normal");
        in->deflicker_strength = !strcasecmp(dfs, "strong") ? 1 : !strcasecmp(dfs, "max") ? 2 : 0;
        pthread_mutex_init(&in->lock, NULL);
        tally_settings(in);
        snprintf(in->cec_dev, sizeof in->cec_dev, "%s", icfg(n, "CEC", ""));
        const char *remote = icfg(n, "REMOTE", "");
        in->remote = !strcmp(remote, "bluetooth") ? REMOTE_BT : !strcmp(remote, "cec") && *in->cec_dev ? REMOTE_CEC
                                                                                                       : REMOTE_OFF;
    }
    if (!nin) {
        LOG("no outgoing streams configured");
        return 0;
    }
    bool need_ndi = false;
    for (int i = 0; i < nin; i++)
        need_ndi |= !ins[i].rtp && !ins[i].srt;

    /* The NDI Advanced SDK's library is libndi_advanced.so.6 (its soname). */
    void *lib = dlopen(NDILIB_LIBRARY_NAME, RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        lib = dlopen("libndi_advanced.so.6", RTLD_NOW | RTLD_LOCAL);
    const NDIlib_v6 *(*load)(void) = lib ? (const NDIlib_v6 *(*)(void))dlsym(lib, "NDIlib_v6_load") : NULL;
    ndi = load ? load() : NULL;
    if (ndi && !ndi->initialize())
        ndi = NULL;
    if (!ndi && need_ndi) {
        LOG("cannot load/initialise NDI");
        return 1;
    }
    if (!ndi)
        LOG("NDI not available: sending H.264 RTP and SRT only");
    ndi_target_bit_rate = !lib ? NULL : (int (*)(NDIlib_send_instance_t, const NDIlib_video_frame_v2_t *))dlsym(
        lib, "NDIlib_send_get_target_bit_rate");
    ndi_keyframe_required = !lib ? NULL : (bool (*)(NDIlib_send_instance_t, const NDIlib_video_frame_v2_t *))dlsym(
        lib, "NDIlib_send_is_keyframe_required");
    hwenc_find();
    /* The senders are made one after another in input order, not by the input threads as they start:
     * each takes the next free port, so input 1 gets the lower port every time (receivers that remember
     * a stream's address are less likely to find another input there after a restart). RTP and SRT
     * inputs have none. */
    for (int i = 0; i < nin; i++) {
        NDIlib_send_create_t sc = { .p_ndi_name = ins[i].name, .p_groups = NULL, .clock_video = false,
                                    .clock_audio = false };
        ins[i].send = ins[i].rtp || ins[i].srt ? NULL : ndi->send_create(&sc);
    }
    tally_net_start(ins, nin);
    for (int i = 0; i < nin; i++)
        pthread_create(&ins[i].thr, NULL, input_thread, &ins[i]);
    for (int i = 0; i < nin; i++)
        pthread_join(ins[i].thr, NULL);
    tally_net_stop();
    if (ndi)
        ndi->destroy();
    return 0;
}
