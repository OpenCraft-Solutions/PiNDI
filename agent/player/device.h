/* This device's serial number and IP address; atomic file writes. */
#ifndef PLAYER_DEVICE_H
#define PLAYER_DEVICE_H

#include "common.h"

extern char serial[64];

void read_serial(char *out, size_t n);
void read_ip(char *out, size_t n);
void write_file_atomic(const char *path, const char *data);

#endif
