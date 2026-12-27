/* The TV remote's buttons, passed on to the device the picture comes from. */
#ifndef PLAYER_FORWARD_H
#define PLAYER_FORWARD_H

#include "common.h"

struct output;

/* How an output's source is reached now (forward.c, fwd_mu). */
enum { FWD_NONE, FWD_NDI, FWD_SRT, FWD_LOCAL };
struct forward {
    int way;
    bool accepts;                /* the sender said it takes buttons */
    NDIlib_recv_instance_t recv; /* FWD_NDI */
    int sock;                    /* FWD_SRT */
    char path[64];               /* FWD_LOCAL: the input's socket */
    char name[256];
};

bool forward_offered(const char *md);
void forward_new(struct output *o, const char *name);
void forward_ndi(struct output *o, NDIlib_recv_instance_t recv);
void forward_srt(struct output *o, int sock);
void forward_local(struct output *o, const char *feed, const char *name);
void forward_none(struct output *o);
bool forward_to(struct output *o, char *name, size_t n);
bool forward_cec(struct output *o, const uint8_t *msg, int len);

#endif
