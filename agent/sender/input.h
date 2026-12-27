/* An input and all of its state. */
#ifndef SENDER_INPUT_H
#define SENDER_INPUT_H

#include "common.h"

#include "rtp_out.h"
#include "srt_lib.h"
#include "srt_peer.h"

struct local_feed;

/* ------------------------------------------------------------------ input thread */

struct input {
    int n;
    char device[256], name[128], mode_s[64];
    bool audio_on;
    bool audio_sync; /* keep the audio in step with this Pi's clock (PINDI_IN<n>_AUDIO_SYNC) */
    bool hx; /* PINDI_IN<n>_CODEC=hx: NDI|HX through the hardware H.264 encoder */
    bool rtp; /* PINDI_IN<n>_CODEC=rtp: H.264 over RTP through the hardware encoder; no NDI sender */
    char rtp_dest[64];
    struct rtp_out r; /* open while sending (r.fd >= 0) */
    bool srt; /* PINDI_IN<n>_CODEC=srt: H.264 over SRT through the hardware encoder; no NDI sender */
    char srt_url[256];
    struct srt_out s; /* s.thr_on while it can send */
    bool offer; /* PINDI_IN<n>_OFFER_SRT: an NDI input also offers H.264 over SRT to PiNDI decoders, in s */
    int kbps; /* rtp, srt (and the offer): PINDI_IN<n>_KBPS, 0 = automatic */
    bool video_range; /* PINDI_IN<n>_RANGE=video: the device's JPEG is already 16-235 (else converted) */
    pthread_t thr, athr;
    NDIlib_send_instance_t send;
    int w, h, fps_n, fps_d; /* last capture mode, for the black "no signal" frames */
    uint8_t *black;
    pthread_mutex_t lock;
    char audio[256]; /* audio status line (lock) */
    struct local_feed *lf; /* header of in<n>.local (fixed mapping, the audio thread uses it too) */
    int lf_fd;
    uint8_t *lf_frames;    /* its frame slots (remapped when the capture mode changes) */
    size_t lf_frames_len;
    char csi_why[192];     /* CSI-2 bridge: why there was no picture at the last try (logged on change) */
    int hdmi_rate;         /* CSI-2 bridge: its HDMI source's audio sample rate (LOAD/STORE), 0 = unknown */
    uint64_t thumb_ms;     /* when the last preview was made (the decode workers share it) */
    int antiflicker;       /* PINDI_IN<n>_ANTIFLICKER: a USB camera's power line frequency (V4L2 menu value:
                              0 off, 1 50 Hz, 2 60 Hz, 3 auto), -1 = leave the camera's own setting */
    int shutter;           /* PINDI_IN<n>_SHUTTER: a USB camera's exposure, 1/shutter s; 0 = automatic, -1 = leave */
    int deflicker_ms;      /* PINDI_IN<n>_DEFLICKER: averaging window, 0 = off */
    int deflicker_strength; /* PINDI_IN<n>_DEFLICKER_STRENGTH: index in df_strengths */
    char camctl[160];      /* what the camera's flicker settings came to (input thread) */
    char picture[256];     /* status line: camera settings and deflicker (lock) */
    uint64_t frame_ms;     /* when the device last gave a frame (LOAD/STORE) */
    int tally;             /* TALLY_*: what a switcher does with it (LOAD/STORE; tally_thread) */
    int remote;            /* REMOTE_*: where the TVs' remote buttons go (PINDI_IN<n>_REMOTE; cec_out.c) */
    char cec_dev[256];     /* PINDI_IN<n>_CEC: the USB-CEC adapter to the device, for REMOTE_CEC */
    char cec_state[128];   /* what it does (lock) */
    int tally_said[2];     /* the same from each source, TALLY_FROM_* (tally_lock) */
    int tally_address;     /* PINDI_IN<n>_TALLY: its address in TSL UMD tally (tally_net.c), -1 = none */
    pthread_mutex_t tally_lock;
    uint64_t tally_start;  /* when the light was ready, 0 = not yet (tally_lock) */
    int led_shown;         /* the colour lit, -1 = none (tally_lock) */
    int led_pin[3];        /* PINDI_IN<n>_LED_RED, _GREEN, _BLUE: the tally light's GPIOs, -1 = none */
    bool led_anode;        /* PINDI_IN<n>_LED_COMMON=anode: lit when the pin is low */
    int led_fd[3];         /* the pins, -1 = not open */
    char tally_why[96];    /* what is wrong with the tally or its light (lock) */
};

#endif
