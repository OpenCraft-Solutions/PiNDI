/* This device's serial number; atomic file writes; ioctl. */
#ifndef SENDER_DEVICE_H
#define SENDER_DEVICE_H

#include "common.h"

void read_serial(void);
void write_file_atomic(const char *path, const char *data);
int xioctl(int fd, unsigned long req, void *arg);

#endif
