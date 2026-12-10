/* CSI-2 bridges: the media controller graph, its links and formats. */
#include "csi_graph.h"
#include "device.h"

#include <linux/media-bus-format.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>

/* A camera connector's receiver (rp1-cfe, unicam): its bus info ("platform:1f00110000.csi") in bus. */
bool csi_receiver(int fd, char *bus, size_t n)
{
    struct v4l2_capability cap = { 0 };
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap))
        return false;
    snprintf(bus, n, "%s", (const char *)cap.bus_info);
    return !strcmp((const char *)cap.driver, "rp1-cfe") || !strcmp((const char *)cap.driver, "unicam");
}

/* A device-tree property of big-endian cells: how many, the first n in v. */
static int dt_cells(const char *path, uint32_t *v, int n)
{
    uint8_t b[64];
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t len = fread(b, 1, sizeof b, f);
    fclose(f);
    for (int i = 0; i < n && (size_t)i * 4 + 4 <= len; i++)
        v[i] = (uint32_t)b[i * 4] << 24 | (uint32_t)b[i * 4 + 1] << 16 | (uint32_t)b[i * 4 + 2] << 8 | b[i * 4 + 3];
    return (int)(len / 4);
}

/* Lanes and link frequency from the bridge's device-tree endpoint (dir: its of_node). */
void csi_dt(struct csi *c, const char *dir)
{
    char p[PATH_MAX + 64];
    uint32_t v[2] = { 0 };
    snprintf(p, sizeof p, "%s/port/endpoint/data-lanes", dir);
    int lanes = dt_cells(p, v, 1);
    snprintf(p, sizeof p, "%s/port/endpoint/link-frequencies", dir);
    if (dt_cells(p, v, 2) >= 2)
        c->link_hz = (uint64_t)v[0] << 32 | v[1];
    if (lanes > 0)
        c->lanes = lanes;
}

/* /dev node of a character device number, opened. */
int open_devnum(uint32_t major, uint32_t minor)
{
    char p[96], line[128], node[160] = "";
    snprintf(p, sizeof p, "/sys/dev/char/%u:%u/uevent", major, minor);
    FILE *f = fopen(p, "r");
    if (!f)
        return -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "DEVNAME=", 8)) {
            line[strcspn(line, "\n")] = 0;
            snprintf(node, sizeof node, "/dev/%s", line + 8);
        }
    fclose(f);
    return *node ? open(node, O_RDWR | O_NONBLOCK | O_CLOEXEC) : -1;
}

/* The media device of the receiver with this bus info, with all its entities and links (each link
 * once: the media API lists them from their source side). */
int csi_graph_load(const char *bus, struct csi_graph *g)
{
    for (int i = 0; i < 16; i++) {
        char p[32];
        snprintf(p, sizeof p, "/dev/media%d", i);
        int mfd = open(p, O_RDWR | O_CLOEXEC);
        if (mfd < 0)
            continue;
        struct media_device_info info = { 0 };
        if (xioctl(mfd, MEDIA_IOC_DEVICE_INFO, &info) || strcmp(info.bus_info, bus)) {
            close(mfd);
            continue;
        }
        g->nent = g->nlink = 0;
        uint32_t id = 0;
        for (;;) {
            struct media_entity_desc e = { .id = id | MEDIA_ENT_ID_FLAG_NEXT };
            if (g->nent >= CSI_ENTS || xioctl(mfd, MEDIA_IOC_ENUM_ENTITIES, &e))
                break;
            id = e.id;
            g->ent[g->nent++] = e;
            struct media_pad_desc pads[16];
            struct media_link_desc links[16];
            struct media_links_enum le = { .entity = e.id, .pads = pads, .links = links };
            if (e.pads > 16 || e.links > 16 || xioctl(mfd, MEDIA_IOC_ENUM_LINKS, &le))
                continue;
            for (int k = 0; k < e.links && g->nlink < CSI_LINKS; k++)
                g->link[g->nlink++] = links[k];
        }
        return mfd;
    }
    return -1;
}

static const struct media_entity_desc *csi_ent(const struct csi_graph *g, uint32_t id)
{
    for (int i = 0; i < g->nent; i++)
        if (g->ent[i].id == id)
            return &g->ent[i];
    return NULL;
}

/* Entity from feeds entity to (through links, enabled or not). */
static bool csi_feeds(const struct csi_graph *g, uint32_t from, uint32_t to, int depth)
{
    if (from == to)
        return true;
    for (int k = 0; depth < 8 && k < g->nlink; k++)
        if (g->link[k].sink.entity == to && csi_feeds(g, from, g->link[k].source.entity, depth + 1))
            return true;
    return false;
}

int subdev_fmt(int fd, uint32_t pad, int w, int h)
{
    struct v4l2_subdev_format f = { .which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = pad };
    f.format.width = (uint32_t)w;
    f.format.height = (uint32_t)h;
    f.format.code = MEDIA_BUS_FMT_UYVY8_1X16;
    f.format.field = V4L2_FIELD_NONE;
    f.format.colorspace = V4L2_COLORSPACE_SRGB;
    return xioctl(fd, VIDIOC_SUBDEV_S_FMT, &f);
}

/* From the video node back to the bridge: enable each link on the way (the Pi 5's CSI-2 subdev also
 * feeds its ISP front end, which PiNDI doesn't use) and give both pads of every hop the format. */
const char *csi_route(int mfd, const struct csi_graph *g, uint32_t video, uint32_t bridge, int w, int h)
{
    uint32_t ent = video;
    for (int hop = 0; hop < 8 && ent != bridge; hop++) {
        const struct media_link_desc *l = NULL;
        for (int k = 0; k < g->nlink && !l; k++)
            if (g->link[k].sink.entity == ent && csi_feeds(g, bridge, g->link[k].source.entity, 0))
                l = &g->link[k];
        if (!l)
            return "the camera connector's video node has no path to the HDMI bridge";
        if (!(l->flags & MEDIA_LNK_FL_ENABLED)) {
            struct media_link_desc s = *l;
            s.flags |= MEDIA_LNK_FL_ENABLED;
            if (xioctl(mfd, MEDIA_IOC_SETUP_LINK, &s))
                return "cannot connect the HDMI bridge to the camera connector's video node";
        }
        const struct media_entity_desc *src = csi_ent(g, l->source.entity), *snk = csi_ent(g, l->sink.entity);
        int sfd = src && src->dev.major ? open_devnum(src->dev.major, src->dev.minor) : -1;
        if (sfd >= 0) {
            subdev_fmt(sfd, l->source.index, w, h);
            close(sfd);
        }
        if (ent != video && snk && snk->dev.major && (sfd = open_devnum(snk->dev.major, snk->dev.minor)) >= 0) {
            subdev_fmt(sfd, l->sink.index, w, h);
            close(sfd);
        }
        ent = l->source.entity;
    }
    return ent == bridge ? NULL : "the camera connector's video node has no path to the HDMI bridge";
}
