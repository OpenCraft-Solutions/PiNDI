/* CSI-2 HDMI bridges (TC358743): EDID, setup, sound, signal changes. */
#ifndef SENDER_CSI_H
#define SENDER_CSI_H

#include "common.h"

struct csi;
struct mode;

const char *csi_setup(int n, int fd, const char *bus, struct csi *c, struct mode *m);
int csi_audio_rate(const struct csi *c);
bool csi_changed(struct csi *c);
void csi_close(struct csi *c, int fd);

#endif
