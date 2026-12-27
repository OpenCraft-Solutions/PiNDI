/* The buttons of the TVs' remotes that show an input, to the device it captures: HDMI-CEC or Bluetooth. */
#ifndef SENDER_CEC_OUT_H
#define SENDER_CEC_OUT_H

#include "common.h"

struct input;

#define CEC_OFFER "<pindi_cec version=\"1\"/>" /* NDI connection metadata: this input takes buttons */

/* Where an input passes the buttons on (PINDI_IN<n>_REMOTE): nowhere, a USB-CEC adapter, the Bluetooth remote. */
enum { REMOTE_OFF, REMOTE_CEC, REMOTE_BT };
#ifndef BT_REMOTE_SOCKET /* (the test has its own) */
#define BT_REMOTE_SOCKET "/run/pindi-bt/remote.sock" /* pindi-bt-remote (web/bt_remote.py) */
#endif

void *cec_thread(void *arg);

#endif
