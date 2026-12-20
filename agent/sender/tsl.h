/* TSL UMD, the industry's tally protocol: its messages. */
#ifndef SENDER_TSL_H
#define SENDER_TSL_H

#include "common.h"

#define TSL_ALL 0xffff /* V5.0: every display */
#define TSL_MAX 2048   /* V5.0's longest packet */

/* One display's tally (TALLY_*). */
typedef void (*tsl_fn)(void *ctx, int address, int tally);

/* A stream of messages (a TCP connection), or one datagram at a time. */
struct tsl {
    tsl_fn fn;
    void *ctx;
    int v31_program; /* V3.1: the tally that means program, 1 or 2 (the other one is preview) */
    enum { TSL_IDLE, TSL_V31, TSL_V5 } in; /* the message being received */
    bool dle;        /* V5.0: the byte before was a DLE */
    size_t n, told;  /* bytes of it so far, and how many when it was last passed on */
    uint8_t buf[TSL_MAX + 2];
};

void tsl_stream(struct tsl *t, const uint8_t *p, size_t n);
void tsl_datagram(struct tsl *t, const uint8_t *p, size_t n);

#endif
