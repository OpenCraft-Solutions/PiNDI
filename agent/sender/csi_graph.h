/* CSI-2 bridges: the media controller graph, its links and formats. */
#ifndef SENDER_CSI_GRAPH_H
#define SENDER_CSI_GRAPH_H

#include "common.h"

#include <linux/media.h>

#define CSI_ENTS 32
#define CSI_LINKS 128

struct csi {
    int sd;           /* the bridge's subdev node, or the video node (no media controller); -1 = none */
    bool own_sd;      /* sd was opened here */
    int lanes;        /* CSI-2 data lanes the board is wired for (device tree) */
    uint64_t link_hz; /* CSI-2 link frequency (device tree) */
    char why[192];    /* why there is no picture */
};

struct csi_graph {
    int nent, nlink;
    struct media_entity_desc ent[CSI_ENTS];
    struct media_link_desc link[CSI_LINKS];
};

bool csi_receiver(int fd, char *bus, size_t n);
void csi_dt(struct csi *c, const char *dir);
int open_devnum(uint32_t major, uint32_t minor);
int csi_graph_load(const char *bus, struct csi_graph *g);
int subdev_fmt(int fd, uint32_t pad, int w, int h);
const char *csi_route(int mfd, const struct csi_graph *g, uint32_t video, uint32_t bridge, int w, int h);

#endif
