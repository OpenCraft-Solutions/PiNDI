/* SRT offers: streams other PiNDIs offer, probed. */
#ifndef PLAYER_SRT_OFFER_H
#define PLAYER_SRT_OFFER_H

#include "common.h"

/* PINDI_OUT<n>_VIA: how a stream from another PiNDI is received. auto: H.264 over SRT when its sender
 * offers it (pindi-sender's offer_open) and this board decodes H.264 in hardware (Pi 3/4), else NDI. ndi:
 * never SRT. srt: only SRT (NDI just finds the sender: no picture from one that doesn't offer it). A stream
 * set as rtp:// or srt:// is received that way whatever this says. */
enum { TR_AUTO, TR_NDI, TR_SRT };

bool offer_parse(const char *md, const char *ndi_url, char *url, size_t n);

/* Is an offer worth taking? Tried on the side while NDI goes on showing the stream: it is, when the sender
 * sends something within 3 s (one with all its places taken accepts the call and closes it at once). */
struct offer_probe {
    pthread_t thr;
    bool on;
    int result; /* LOAD/STORE: 0 running, 1 yes, -1 no */
    char url[96];
};

void *offer_probe_thread(void *arg);
int offer_probe_reap(struct offer_probe *p);

#endif
