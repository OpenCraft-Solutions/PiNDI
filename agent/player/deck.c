/* Control surfaces (keypads): drivers and opening one. */
#include "deck.h"
#include "deck_mirabox.h"

#include <jpeglib.h>

/* A picture as JPEG (quality 90): rgb, w x h, 3 bytes a pixel. Freed by the caller. */
unsigned char *deck_jpeg(const uint8_t *rgb, int w, int h, unsigned long *len)
{
    struct jpeg_compress_struct ci;
    struct jpeg_error_mgr je;
    unsigned char *out = NULL;
    *len = 0;
    ci.err = jpeg_std_error(&je);
    jpeg_create_compress(&ci);
    jpeg_mem_dest(&ci, &out, len);
    ci.image_width = (JDIMENSION)w;
    ci.image_height = (JDIMENSION)h;
    ci.input_components = 3;
    ci.in_color_space = JCS_RGB;
    jpeg_set_defaults(&ci);
    jpeg_set_quality(&ci, 90, TRUE);
    jpeg_start_compress(&ci, TRUE);
    while (ci.next_scanline < ci.image_height) {
        JSAMPROW row = (JSAMPROW)rgb + (size_t)ci.next_scanline * w * 3;
        jpeg_write_scanlines(&ci, &row, 1);
    }
    jpeg_finish_compress(&ci);
    jpeg_destroy_compress(&ci);
    return out;
}

static const struct deck_driver deck_drivers[] = {
    { .name = "Mirabox StreamDock 15-key", .vid = 0x1500, .pid = 0x3005, .usage_page = 0xffa0, .rows = 3,
      .cols = 5, .key_px = 95, .side = 3, .side_px = 82, .keepalive_ms = 10000, .init = mb_init,
      .image = mb_image, .commit = mb_commit, .keepalive = mb_keepalive, .key = mb_key, .close = mb_close },
};

/* The supported models, one by one; NULL after the last. */
const struct deck_driver *deck_driver_at(size_t i)
{
    return i < sizeof deck_drivers / sizeof deck_drivers[0] ? &deck_drivers[i] : NULL;
}

/* Whether a USB ID is a supported keypad's. */
bool deck_known(uint16_t vid, uint16_t pid)
{
    for (size_t k = 0; k < sizeof deck_drivers / sizeof deck_drivers[0]; k++)
        if (deck_drivers[k].vid == vid && deck_drivers[k].pid == pid)
            return true;
    return false;
}

/* The first usage page in a HID report descriptor (0: none found). */
static unsigned hid_usage_page(const uint8_t *rd, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned tag = rd[i], size = tag & 3 ? 1u << ((tag & 3) - 1) : 0;
        if ((tag & 0xfc) == 0x04 && i + size < n) /* Usage Page */
            return size == 1 ? rd[i + 1] : size == 2 ? (unsigned)(rd[i + 1] | rd[i + 2] << 8) : 0;
        i += size;
    }
    return 0;
}

/* Find and open a supported keypad: d's driver, file and path. *denied: one is there, but not open to this user. */
bool deck_open(struct deck *d, bool *denied)
{
    *denied = false;
    for (int i = 0; i < 32; i++) {
        char p[96], line[256];
        snprintf(p, sizeof p, "/sys/class/hidraw/hidraw%d/device/uevent", i);
        FILE *f = fopen(p, "r");
        if (!f)
            continue;
        unsigned bus = 0, vid = 0, pid = 0;
        while (fgets(line, sizeof line, f))
            sscanf(line, "HID_ID=%x:%x:%x", &bus, &vid, &pid);
        fclose(f);
        for (size_t k = 0; k < sizeof deck_drivers / sizeof deck_drivers[0]; k++) {
            const struct deck_driver *drv = &deck_drivers[k];
            if (vid != drv->vid || pid != drv->pid)
                continue;
            if (drv->usage_page) {
                uint8_t rd[64];
                snprintf(p, sizeof p, "/sys/class/hidraw/hidraw%d/device/report_descriptor", i);
                int fd = open(p, O_RDONLY | O_CLOEXEC);
                ssize_t got = fd >= 0 ? read(fd, rd, sizeof rd) : -1;
                if (fd >= 0)
                    close(fd);
                if (got > 0 && hid_usage_page(rd, (size_t)got) != drv->usage_page)
                    continue; /* another interface of it (a keyboard, ...) */
            }
            snprintf(d->path, sizeof d->path, "/dev/hidraw%d", i);
            d->fd = open(d->path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (d->fd >= 0) {
                d->drv = drv;
                return true;
            }
            if (errno == EACCES || errno == EPERM)
                *denied = true;
        }
    }
    return false;
}
