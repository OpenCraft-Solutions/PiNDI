/* Shared memory for pindi-player: an input's pictures and sound for this device's own outputs. */
#include "local_feed.h"
#include "input.h"

/* ------------------------------------------------------------------ shared memory for pindi-player */

/* Keep in sync with player/local_input.c. Frames: LOCAL_SLOTS slots of slot_size bytes from LOCAL_DATA,
 * planar Y, U, V. A slot's slot_seq is 0 while it is being written. */
#define LOCAL_MAGIC 0x4c444e50 /* "PNDL" */
#define LOCAL_DATA 262144

/* Somebody (pindi-player) has read the feed within the last 1.5 s. */
bool local_wanted(struct local_feed *lf)
{
    if (!lf)
        return false;
    uint64_t r = LOAD(lf->reader_ms);
    return r && now_ms() - r < 1500;
}

/* Create in<n>.local, or resize its frame slots for a new capture mode. */
bool local_setup(struct input *in, int w, int h, uint32_t fmt, int fps_n, int fps_d)
{
    if (!in->lf) {
        char path[64];
        snprintf(path, sizeof path, RUN_DIR "/in%d.local", in->n);
        in->lf_fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (in->lf_fd < 0 || ftruncate(in->lf_fd, LOCAL_DATA))
            return false;
        in->lf = mmap(NULL, LOCAL_DATA, PROT_READ | PROT_WRITE, MAP_SHARED, in->lf_fd, 0);
        if (in->lf == MAP_FAILED) {
            in->lf = NULL;
            return false;
        }
        snprintf(in->lf->name, sizeof in->lf->name, "%s", in->name);
        in->lf->version = 1;
        STORE(in->lf->magic, LOCAL_MAGIC);
    }
    struct local_feed *lf = in->lf;
    size_t slot = (size_t)w * h * 2, len = slot * LOCAL_SLOTS;
    if (in->lf_frames && in->lf_frames_len != len) {
        munmap(in->lf_frames, in->lf_frames_len);
        in->lf_frames = NULL;
    }
    STORE(lf->seq, 0); /* readers wait for the first frame of the new layout */
    for (int i = 0; i < LOCAL_SLOTS; i++)
        STORE(lf->slot_seq[i], 0);
    if (!in->lf_frames) {
        if (ftruncate(in->lf_fd, LOCAL_DATA + len))
            return false;
        in->lf_frames = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, in->lf_fd, LOCAL_DATA);
        if (in->lf_frames == MAP_FAILED) {
            in->lf_frames = NULL;
            return false;
        }
        in->lf_frames_len = len;
    }
    lf->w = w;
    lf->h = h;
    lf->fps_n = fps_n;
    lf->fps_d = fps_d;
    lf->fmt = fmt;
    STORE(lf->slot_size, (uint32_t)slot);
    return true;
}
