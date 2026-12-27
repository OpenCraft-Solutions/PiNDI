/* An input's thread, and offers of its SRT stream. */
#include "input_thread.h"
#include "audio.h"
#include "black.h"
#include "capture.h"
#include "capture_mode.h"
#include "cec_out.h"
#include "hwenc.h"
#include "input.h"
#include "local_feed.h"
#include "rtp_out.h"
#include "srt.h"
#include "srt_peer.h"
#include "status.h"
#include "tally.h"

/* PINDI_IN<n>_OFFER_SRT (on unless "off"): an NDI input also offers its picture as H.264 over SRT, for
 * PiNDI decoders only. It is told to receivers in the NDI connection metadata as
 *     <pindi_offer version="1" srt_port="9101" codec="h264"/>
 * and a PiNDI decoder that reads it may call that port instead of receiving NDI (its
 * PINDI_OUT<n>_VIA). Nothing is encoded until one does: the hardware encoder is opened for the first
 * and closed a while after the last. Other NDI receivers never see a difference. */
#define OFFER_PORT_BASE 9100
static void offer_open(struct input *in, NDIlib_send_instance_t send)
{
    if (!*enc_dev) {
        LOG("input %d: no hardware H.264 encoder: not offering H.264 over SRT to PiNDI decoders", in->n);
        in->offer = false;
        return;
    }
    char url[48], md[160];
    /* 40 ms to resend a lost packet (the default is 120): plenty on a local network, and every ms shows. */
    snprintf(url, sizeof url, "srt://:%d?latency=40", OFFER_PORT_BASE + in->n);
    if (!srt_open(&in->s, in->n, url, in->name, in->audio_on)) {
        LOG("input %d: not offering H.264 over SRT: %s", in->n, in->s.state);
        in->offer = false; /* srt_close is still due: srt_open may have set things up */
        srt_close(&in->s);
        return;
    }
    snprintf(md, sizeof md, "<pindi_offer version=\"1\" srt_port=\"%d\" codec=\"h264\"/>", OFFER_PORT_BASE + in->n);
    NDIlib_metadata_frame_t f = { .length = 0, .timecode = NDIlib_send_timecode_synthesize, .p_data = md };
    ndi->send_add_connection_metadata(send, &f);
}

void *input_thread(void *arg)
{
    struct input *in = arg;
    NDIlib_send_instance_t send = in->send; /* made by main, in input order (none for RTP and SRT) */
    if (!send && !in->rtp && !in->srt) {
        LOG("input %d: cannot create NDI sender \"%s\"", in->n, in->name);
        status(in, "cannot create NDI sender", NULL, 0, 0, 0);
        return NULL;
    }
    in->r.fd = -1;
    if (in->rtp) /* before the audio thread, which sends on it too */
        rtp_open(&in->r, in->n, in->rtp_dest, in->name, in->audio_on, 0);
    if (in->srt)
        srt_open(&in->s, in->n, in->srt_url, in->name, in->audio_on);
    if (in->remote && send) { /* before the offer: a decoder that takes that leaves NDI */
        NDIlib_metadata_frame_t f = { .length = 0, .timecode = NDIlib_send_timecode_synthesize, .p_data = CEC_OFFER };
        ndi->send_add_connection_metadata(send, &f);
    }
    if (in->offer)
        offer_open(in, send);
    pthread_t cthr;
    bool cec = in->remote && !pthread_create(&cthr, NULL, cec_thread, in);
    bool athr = in->audio_on && !pthread_create(&in->athr, NULL, audio_thread, in);
    pthread_t tthr;
    bool tally = !pthread_create(&tthr, NULL, tally_thread, in);
    if (!in->audio_on)
        set_audio_status(in, "off");
    while (running) {
        run_device(in, send);
        for (int i = 0; i < 20 && running; i++) {
            if (i % 10 == 0)
                send_black(in, send);
            usleep(100000);
        }
    }
    free(in->black);
    if (athr)
        pthread_join(in->athr, NULL);
    if (cec)
        pthread_join(cthr, NULL);
    if (tally)
        pthread_join(tthr, NULL);
    rtp_close(&in->r);
    if (in->srt || in->offer)
        srt_close(&in->s);
    if (send)
        ndi->send_destroy(send);
    return NULL;
}
