/* An input's status file. */
#include "status.h"
#include "device.h"
#include "input.h"
#include "local_feed.h"

/* The status's picture line: the camera's flicker settings and what the deflicker does (df: or ""). */
void set_picture_status(struct input *in, const char *df)
{
    pthread_mutex_lock(&in->lock);
    snprintf(in->picture, sizeof in->picture, "%s%s%s", in->camctl, *in->camctl && *df ? ", " : "", df);
    pthread_mutex_unlock(&in->lock);
}

/* NDI timestamp (100 ns since 1970) of a V4L2 buffer's capture time (monotonic). */
int64_t capture_time(const struct timeval *tv)
{
    struct timespec rt, mt;
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_MONOTONIC, &mt);
    int64_t age_us = ((int64_t)mt.tv_sec * 1000000 + mt.tv_nsec / 1000) - ((int64_t)tv->tv_sec * 1000000 + tv->tv_usec);
    if (!tv->tv_sec || age_us < 0 || age_us > 1000000)
        age_us = 0;
    return ((int64_t)rt.tv_sec * 1000000 + rt.tv_nsec / 1000 - age_us) * 10;
}

void set_audio_status(struct input *in, const char *s)
{
    pthread_mutex_lock(&in->lock);
    snprintf(in->audio, sizeof in->audio, "%s", s);
    pthread_mutex_unlock(&in->lock);
}

/* fps = frames sent, cam_fps = frames from the device, damaged = frames skipped (last 2 s). */
void status(struct input *in, const char *state, const char *mode, double fps, double cam_fps, int damaged)
{
    char buf[1280], path[64], audio[sizeof in->audio], picture[sizeof in->picture], tally[sizeof in->tally_why];
    char cec[sizeof in->cec_state];
    pthread_mutex_lock(&in->lock);
    snprintf(audio, sizeof audio, "%s", in->audio);
    snprintf(picture, sizeof picture, "%s", in->picture);
    snprintf(tally, sizeof tally, "%s", in->tally_why);
    snprintf(cec, sizeof cec, "%s", in->cec_state);
    pthread_mutex_unlock(&in->lock);
    snprintf(buf, sizeof buf,
             "state=%s\ndevice=%s\nname=%s\nmode=%s\nfps=%.1f\ncam_fps=%.1f\ndamaged=%d\naudio=%s\npicture=%s\ntally=%s\n"
             "cec=%s\n",
             state, in->device, in->name, mode ? mode : "", fps, cam_fps, damaged, audio, picture, tally, cec);
    snprintf(path, sizeof path, RUN_DIR "/in%d.status", in->n);
    write_file_atomic(path, buf);
}
