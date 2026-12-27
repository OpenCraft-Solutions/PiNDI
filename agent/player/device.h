/* This device's serial number and IP address; atomic file writes. */
#ifndef PLAYER_DEVICE_H
#define PLAYER_DEVICE_H

#include "common.h"

/* A PC has no serial number like a Pi's, which names its streams (OUT_<serial>): install.sh makes one, here. */
#define PC_SERIAL_FILE "/etc/pindi/serial"

extern char serial[64];

void read_serial(char *out, size_t n);
/* A Raspberry Pi (else a PC). */
bool on_pi(void);
void read_ip(char *out, size_t n);
void write_file_atomic(const char *path, const char *data);

#endif
