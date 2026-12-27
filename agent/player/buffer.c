/* Display buffers (DRM dumb buffers) and their pixel formats. */
#include "buffer.h"
#include "gpu_scanout.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

/* ------------------------------------------------------------------ buffers */

int drm_fd = -1;
int wake_pipe[2] = { -1, -1 };

/* XRGB8888 / XBGR8888 / UYVY (one plane) or NV16 / NV12 (Y plane then CbCr plane, one allocation).
 * NV12 is what the hardware H.264 decoder writes: its planes are 16 lines aligned. */
int nv12_rows(int h) { return (h + 15) & ~15; }

bool buf_create(int w, int h, uint32_t fmt, struct buf *b)
{
    bool nv16 = fmt == DRM_FORMAT_NV16, nv12 = fmt == DRM_FORMAT_NV12;
    int bpp = nv16 || nv12 ? 8 : fmt == DRM_FORMAT_UYVY ? 16 : 32;
    struct drm_mode_create_dumb c = { .width = w, .height = nv16 ? h * 2 : nv12 ? nv12_rows(h) * 3 / 2 : h,
                                      .bpp = bpp };
    struct drm_mode_map_dumb m = { 0 };
    memset(b, 0, sizeof *b);
    if (drmIoctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) {
        LOG("display: cannot allocate %dx%d buffer: %s", w, h, strerror(errno));
        return false;
    }
    b->handle = c.handle;
    b->pitch = c.pitch;
    b->size = c.size;
    b->w = w;
    b->h = h;
    b->fmt = fmt;
    b->uv_off = nv16 ? (uint64_t)c.pitch * h : nv12 ? (uint64_t)c.pitch * nv12_rows(h) : 0;
    uint32_t handles[4] = { c.handle, nv16 || nv12 ? c.handle : 0 };
    uint32_t pitches[4] = { c.pitch, nv16 || nv12 ? c.pitch : 0 };
    uint32_t offsets[4] = { 0, (uint32_t)b->uv_off };
    if (drmModeAddFB2(drm_fd, w, h, fmt, handles, pitches, offsets, &b->fb, 0))
        goto fail;
    m.handle = c.handle;
    if (drmIoctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &m))
        goto fail;
    b->map = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, m.offset);
    if (b->map == MAP_FAILED) {
        b->map = NULL;
        goto fail;
    }
    return true;
fail:
    LOG("display: cannot create %dx%d buffer: %s", w, h, strerror(errno));
    if (b->fb)
        drmModeRmFB(drm_fd, b->fb);
    struct drm_mode_destroy_dumb d = { .handle = c.handle };
    drmIoctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    memset(b, 0, sizeof *b);
    return false;
}

/* b's size and layout in ordinary memory, nothing allocated. */
bool buf_layout(int w, int h, uint32_t fmt, struct buf *b)
{
    bool nv16 = fmt == DRM_FORMAT_NV16, nv12 = fmt == DRM_FORMAT_NV12;
    int bpp = nv16 || nv12 ? 8 : fmt == DRM_FORMAT_UYVY ? 16 : 32;
    int rows = nv16 ? h * 2 : nv12 ? nv12_rows(h) * 3 / 2 : h;
    memset(b, 0, sizeof *b);
    if (w < 1 || h < 1)
        return false;
    b->pitch = (uint32_t)(((size_t)w * bpp / 8 + 63) & ~(size_t)63);
    b->size = (uint64_t)b->pitch * rows;
    b->w = w;
    b->h = h;
    b->fmt = fmt;
    b->uv_off = nv16 ? (uint64_t)b->pitch * h : nv12 ? (uint64_t)b->pitch * nv12_rows(h) : 0;
    return true;
}

/* The same layout in ordinary memory, for the CPU only (software scanout): any format, and fast to read back,
 * which a display buffer often isn't (graphics card memory, write-combined). */
bool buf_create_cpu(int w, int h, uint32_t fmt, struct buf *b)
{
    if (!buf_layout(w, h, fmt, b))
        return false;
    b->map = aligned_alloc(64, b->size);
    if (!b->map) {
        LOG("display: cannot allocate %dx%d buffer: %s", w, h, strerror(errno));
        memset(b, 0, sizeof *b);
        return false;
    }
    return true;
}

void buf_destroy(struct buf *b)
{
    if (b->gpu) {
        gpu_buf_destroy(b);
        return;
    }
    if (!b->handle) { /* ordinary memory (buf_create_cpu), or nothing */
        free(b->map);
        memset(b, 0, sizeof *b);
        return;
    }
    if (b->map)
        munmap(b->map, b->size);
    if (b->fb)
        drmModeRmFB(drm_fd, b->fb);
    struct drm_mode_destroy_dumb d = { .handle = b->handle };
    drmIoctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    memset(b, 0, sizeof *b);
}

/* The Pi 3/4 HVS has no packed 4:2:2 format, so split UYVY into NV16 (Y plane + CbCr plane). */
void uyvy_to_nv16(const uint8_t *s, uint8_t *y, uint8_t *uv, int w)
{
    int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    for (; x + 32 <= w; x += 32) {
        uint8x16x4_t p = vld4q_u8(s + x * 2); /* U Y0 V Y1 */
        uint8x16x2_t luma = { { p.val[1], p.val[3] } };
        uint8x16x2_t chroma = { { p.val[0], p.val[2] } };
        vst2q_u8(y + x, luma);
        vst2q_u8(uv + x, chroma);
    }
#endif
    for (; x + 2 <= w; x += 2) {
        const uint8_t *p = s + x * 2;
        uv[x] = p[0];
        y[x] = p[1];
        uv[x + 1] = p[2];
        y[x + 1] = p[3];
    }
}
