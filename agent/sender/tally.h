/* An input's tally, and its light: an RGB LED on GPIO pins. */
#ifndef SENDER_TALLY_H
#define SENDER_TALLY_H

#include "common.h"

struct input;

enum { TALLY_NONE, TALLY_PREVIEW, TALLY_PROGRAM };
enum { LED_RED, LED_GREEN, LED_BLUE, LED_COLOURS };

void tally_settings(struct input *in);
void *tally_thread(void *arg);

#endif
