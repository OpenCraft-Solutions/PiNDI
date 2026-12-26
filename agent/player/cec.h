/* HDMI-CEC: the TV on and off, and the remote control. */
#ifndef PLAYER_CEC_H
#define PLAYER_CEC_H

#include "common.h"

#include <linux/cec.h>

struct output;
struct rc_state;

enum { CEC_TX_WAKE = 1, CEC_TX_STANDBY = 2 };

void cec_send(struct output *o, const char *cmd, int tx);
void cec_power(struct output *o, bool on);
void cec_tx_msg(struct rc_state *r, int to, const uint8_t *data, int len);
void cec_announce(struct rc_state *r);
void cec_start(void);

#endif
